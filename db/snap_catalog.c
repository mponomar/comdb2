/*
   Copyright 2026 Bloomberg Finance L.P.

   Licensed under the Apache License, Version 2.0 (the "License");
   you may not use this file except in compliance with the License.
   You may obtain a copy of the License at

       http://www.apache.org/licenses/LICENSE-2.0

   Unless required by applicable law or agreed to in writing, software
   distributed under the License is distributed on an "AS IS" BASIS,
   WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
   See the License for the specific language governing permissions and
   limitations under the License.
 */

/*
 * The tables a modsnap snapshot sees, when a schema change committed after
 * its start LSN.
 *
 * A snapshot's catalog is linked on a list before the snapshot picks its
 * start LSN (snap_catalog_register()).  Each schema change marks, on every
 * catalog on the list, the names of the tables it changes, or that the
 * views and lua functions changed, or everything (snap_catalog_mark_*()).
 * It marks with the schema lock held for write until it commits, or after
 * it commits; a statement holds the schema lock for read.  So a snapshot
 * that the change did not mark started after it, and sees the current
 * tables.  A snapshot whose start LSN is older than this node's state (AS
 * OF, a hasql retry, a durable LSN) may have missed marks: it starts with
 * everything marked if a schema change may be after its start LSN
 * (snap_catalog_started()).
 *
 * A snapshot sees the system catalog until it is marked.  At its next
 * statement, snap_catalog_prepare() reads what was marked from llmeta as of
 * the start LSN: a table whose csc2 version and file versions are the same
 * now is the current table.  Any other table is an entry of the catalog,
 * opened again from its csc2 and its files as of the start LSN: the files of
 * a dropped or rebuilt table stay on disk until the log that removed them is
 * deleted, and the snapshot holds that log.  A table created after the start
 * LSN is an entry with no table.  The tables of the catalog are the current
 * tables without an entry, and the tables of the entries.  An entry stays
 * until the snapshot ends.
 *
 * A snapshot never reads the current tables in place of the tables as of
 * its start LSN.  If llmeta cannot be read as of the start LSN, every
 * statement of the snapshot fails (snap_catalog_prepare() returns an error).
 * The snapshot cannot start if the logs no longer reach back to its start
 * LSN (bdb_check_modsnap_start()), and once it starts, log deletion keeps
 * them.  So the catalog is exact, and it needs no schema change history: it
 * compares llmeta as of the start LSN with llmeta now.  That takes two
 * things: everything a read depends on is in llmeta and compared here, and
 * every change to it marks the catalogs.
 *
 * The old files of a table can be gone: "delfiles" removes the files that
 * llmeta does not name, even if the logs still do.  We only find out when we
 * open them.  Such a table, or any table whose old files do not open, is in
 * the catalog without files, so that sqlite knows it, and a statement that
 * uses it fails (see snap_catalog_table_unavailable()).  The other tables of
 * the catalog are not affected.
 *
 * sqlite sees the catalog through its own sqlite_master entries, and
 * get_dbtable_by_name() returns its tables on the sql thread of the snapshot.
 * The snapshot cannot write an old table.
 *
 * An old table is loaded as startup loads a table (catalog.c), with one
 * exception: it has no reverse constraints (populate_reverse_constraints()).
 * Only writes and schema changes read them, and neither uses an old table.
 * Building them would also link the catalogs: the referenced table, current
 * or old, would point at the constraints of the other, which are freed when
 * the snapshot ends or the current table is reloaded.
 *
 * The views and the time partitions of the catalog are read from llmeta as
 * of the start LSN too.  A rollout that truncates a shard gives the shard new files, so
 * the snapshot reads the shard as an old table.  A truncate partition made
 * from an existing table names that table after its first shard in sql (see
 * timepart_views_sqlalias()); an old table gets the name as of the start
 * LSN.
 *
 * So are the lua sql functions sqlite registers (get_sfuncs()), and the
 * stored procedures: a snapshot reads their source through
 * snap_catalog_llmeta_tran(), as of its start LSN, whether or not its catalog
 * is active, and a procedure dropped or replaced since runs as it was.  The
 * procedures need no catalog: they are read when they run.
 */

#include <inttypes.h>

#include "comdb2.h"
#include "sql.h"
#include "tag.h"
#include "macc_glue.h"
#include "comdb2_atomic.h"
#include "snap_catalog.h"
#include "views.h"
#include "catalog.h"
#include "bdb_schemachange.h"
#include <bdb_api.h>
#include <logmsg.h>
#include <sys_wrap.h>

int gbl_test_snap_catalog_fail = 0;

/* An old table: a table as a snapshot saw it before a schema change */
struct snap_table {
    struct snap_table *next;
    char *name;
    int dbopen_gen;
    struct dbtable *db;
    int refs;
    int listed; /* on snap_tables: not unavailable_table() */
};

/* What a snapshot sees under name in place of the current table of that
 * name, if there is one */
struct snap_ent {
    char *name;
    struct snap_table *old; /* NULL: no table */
};

/* A snapshot's catalog.  It is linked on snap_list from before the snapshot
 * picks its start LSN until it ends, and every schema change marks what it
 * changed on every catalog on the list.  The snapshot sees the system
 * catalog until a mark; then, at its next statement, it reads what was
 * marked from llmeta as of its start LSN (snap_catalog_prepare()).  A table
 * that is not the current one is an entry of its own (ents); every other
 * table is the current one.  The schema change marks under the schema lock
 * (or after its commit), and a statement holds the schema lock for read: a
 * current table that the catalog points to is the one the snapshot saw. */
struct snap_catalog {
    /* under snap_list_lk */
    struct snap_catalog *prev, *next;
    uint64_t mark_gen; /* bumped by every mark */
    int full;          /* re-read every table */
    int nstale, stale_alloc;
    char **stale;      /* re-read these tables */

    /* the sql thread's */
    uint64_t built_gen; /* mark_gen when last built */
    int views_gen;      /* gbl_views_gen when last built */
    uint64_t id;        /* 0: the snapshot sees the system catalog */
    int failed;         /* the tables as of the start LSN cannot be read */
    int active;         /* the snapshot sees a catalog of its own: cat */
    int nents;
    struct snap_ent *ents;
    /* the views, time partitions and lua functions as of the start LSN; and,
     * when active, the tables (dbs, num_dbs) and the time partitions
     * (timepart_views: views) the snapshot sees.  Its tables array is
     * unused. */
    struct catalog cat;
    master_entry_t *master;
    int nmaster;
    timepart_views_t *views;
};

static pthread_mutex_t snap_list_lk = PTHREAD_MUTEX_INITIALIZER;
static struct snap_catalog *snap_list;

/* every committed schema change committed at or before sc_lsn: a snapshot
 * that starts at or after it sees them all.  Unknown while sc_lsn_known is
 * 0 */
static pthread_mutex_t sc_lsn_lk = PTHREAD_MUTEX_INITIALIZER;
static int sc_lsn_known;
static unsigned int sc_lsn_file, sc_lsn_offset;

static pthread_mutex_t snap_tables_lk = PTHREAD_MUTEX_INITIALIZER;
static struct snap_table *snap_tables;
static uint64_t snap_seq;

static void forget_sc_lsn(void)
{
    Pthread_mutex_lock(&sc_lsn_lk);
    sc_lsn_known = 0;
    Pthread_mutex_unlock(&sc_lsn_lk);
}

void snap_catalog_sc_committed(unsigned int file, unsigned int offset)
{
    Pthread_mutex_lock(&sc_lsn_lk);
    /* known: no mark since the last time, so no schema change to place */
    if (!sc_lsn_known) {
        sc_lsn_file = file;
        sc_lsn_offset = offset;
        sc_lsn_known = 1;
    }
    Pthread_mutex_unlock(&sc_lsn_lk);
}

/* Return 1 if a schema change may have committed after the LSN.  Call with
 * the schema lock held for read: a schema change that made sc_lsn unknown
 * committed before it released the lock, so the commit LSN now is after it
 * (snap_catalog_sc_committed() gives its own). */
static int sc_after_lsn(uint32_t file, uint32_t offset)
{
    Pthread_mutex_lock(&sc_lsn_lk);
    if (!sc_lsn_known) {
        bdb_get_current_lsn(thedb->bdb_env, &sc_lsn_file, &sc_lsn_offset);
        sc_lsn_known = 1;
    }
    int after = file < sc_lsn_file || (file == sc_lsn_file && offset < sc_lsn_offset);
    Pthread_mutex_unlock(&sc_lsn_lk);
    return after;
}

static void free_stale(struct snap_catalog *c)
{
    for (int i = 0; i < c->nstale; i++)
        free(c->stale[i]);
    free(c->stale);
    c->stale = NULL;
    c->nstale = c->stale_alloc = 0;
}

/* call with snap_list_lk */
static void mark_full(struct snap_catalog *c)
{
    free_stale(c);
    c->full = 1;
    c->mark_gen++;
}

/* call with snap_list_lk */
static void mark_name(struct snap_catalog *c, const char *name)
{
    if (c->full || name == NULL)
        return;
    for (int i = 0; i < c->nstale; i++) {
        if (strcasecmp(c->stale[i], name) == 0)
            return;
    }
    if (c->nstale == c->stale_alloc) {
        int n = c->stale_alloc ? 2 * c->stale_alloc : 4;
        char **stale = realloc(c->stale, n * sizeof(*stale));
        if (stale == NULL) {
            mark_full(c);
            return;
        }
        c->stale = stale;
        c->stale_alloc = n;
    }
    if ((c->stale[c->nstale] = strdup(name)) == NULL) {
        mark_full(c);
        return;
    }
    c->nstale++;
}

void snap_catalog_mark_tables(const char *name1, const char *name2)
{
    forget_sc_lsn();
    Pthread_mutex_lock(&snap_list_lk);
    for (struct snap_catalog *c = snap_list; c; c = c->next) {
        mark_name(c, name1);
        mark_name(c, name2);
        c->mark_gen++;
    }
    Pthread_mutex_unlock(&snap_list_lk);
}

void snap_catalog_mark_meta(void)
{
    forget_sc_lsn();
    Pthread_mutex_lock(&snap_list_lk);
    for (struct snap_catalog *c = snap_list; c; c = c->next)
        c->mark_gen++;
    Pthread_mutex_unlock(&snap_list_lk);
}

void snap_catalog_mark_all(void)
{
    forget_sc_lsn();
    Pthread_mutex_lock(&snap_list_lk);
    for (struct snap_catalog *c = snap_list; c; c = c->next)
        mark_full(c);
    Pthread_mutex_unlock(&snap_list_lk);
}

void snap_catalog_mark_scdone(int type, const char *table, const char *newname)
{
    switch ((scdone_t)type) {
    case alter:
    case fastinit: /* also add */
    case drop:
    case bulkimport:
        /* an add with a second name is a shard of a generic partition */
        if (table == NULL || newname != NULL)
            snap_catalog_mark_all();
        else
            snap_catalog_mark_tables(table, NULL);
        break;
    case rename_table:
    case alias_table:
        if (table == NULL || newname == NULL)
            snap_catalog_mark_all();
        else
            snap_catalog_mark_tables(table, newname);
        break;
    case user_view:
    case lua_sfunc:
    case lua_afunc:
        snap_catalog_mark_meta();
        break;
    /* not in a catalog, or not read differently by a snapshot: compression
     * (each record has its algorithm), the procedures (read as of the start
     * LSN), statistics, the queues and the remote aliases (always live) */
    case setcompr:
    case luareload:
    case sc_analyze:
    case bthash:
    case rowlocks_on:
    case rowlocks_on_master_only:
    case rowlocks_off:
    case genid48_enable:
    case genid48_disable:
    case llmeta_queue_add:
    case llmeta_queue_alter:
    case llmeta_queue_drop:
    case add_queue_file:
    case del_queue_file:
    case default_cons:
    case alias:
        break;
    case views:         /* the time partitions name tables in sql */
    case change_stripe: /* every table */
    default:
        snap_catalog_mark_all();
        break;
    }
}

int snap_catalog_register(struct sqlclntstate *clnt)
{
    snap_catalog_free(&clnt->dbtran.snap_catalog);
    struct snap_catalog *c = calloc(1, sizeof(*c));
    if (c == NULL) {
        logmsg(LOGMSG_ERROR, "%s: out of memory\n", __func__);
        return -1;
    }
    /* before linking: a change to the time partitions after this marks it */
    c->views_gen = gbl_views_gen;
    Pthread_mutex_lock(&snap_list_lk);
    c->next = snap_list;
    if (snap_list)
        snap_list->prev = c;
    snap_list = c;
    Pthread_mutex_unlock(&snap_list_lk);
    clnt->dbtran.snap_catalog = c;
    return 0;
}

void snap_catalog_started(struct sqlclntstate *clnt)
{
    struct snap_catalog *c = clnt->dbtran.snap_catalog;
    if (c == NULL)
        return;
    /* A start LSN older than this node's state: AS OF, a hasql retry, a
     * durable LSN behind the commits this node applied.  A schema change
     * between the two marked the catalogs before this one was linked. */
    if (sc_after_lsn(clnt->modsnap_start_lsn_file, clnt->modsnap_start_lsn_offset)) {
        Pthread_mutex_lock(&snap_list_lk);
        mark_full(c);
        Pthread_mutex_unlock(&snap_list_lk);
    }
}

/* 1 if db has the sql name alias (NULL: its own name), the schema csc2 and
 * the files that llmeta names through tran, 0 if not, -1 if llmeta cannot be
 * read.  The csc2 version alone does not tell: a table without instant
 * schema change keeps version 1 through an index change. */
static int same_table(tran_type *tran, struct dbtable *db, const char *alias, const char *csc2)
{
    unsigned long long vers;
    int bdberr;

    if (db->sqlaliasname ? alias == NULL || strcasecmp(db->sqlaliasname, alias) != 0 : alias != NULL)
        return 0;
    if (db->csc2_schema == NULL || strcmp(db->csc2_schema, csc2) != 0)
        return 0;
    for (int i = 0; i < db->numblobs + 1; i++) {
        if (bdb_get_file_version_data_by_name(tran, db->tablename, i, &vers, &bdberr) < 0)
            return -1;
        if (vers != bdb_get_open_file_version(db->handle, 1, i))
            return 0;
    }
    for (int i = 0; i < db->nix; i++) {
        if (bdb_get_file_version_index_by_name(tran, db->tablename, i, &vers, &bdberr) < 0)
            return -1;
        if (vers != bdb_get_open_file_version(db->handle, 0, i))
            return 0;
    }
    return 1;
}

static void close_old_table(struct dbtable *db)
{
    if (db->handle)
        bdb_close_snapshot(db->handle);
    db->handle = NULL;
    delete_schema(db->tag_tablename);
    free(db->tag_tablename);
    db->tag_tablename = NULL;
    freedb(db);
    free(db);
}

/* Table t, with schema csc2 of version csc2_vers, without files, made as
 * startup makes a table (load_table()).  tpalias: its sql name from its time
 * partition, if llmeta has no alias for it. */
static struct dbtable *new_old_table(tran_type *tran, const struct catalog_table *t, const char *tpalias,
                                     const char *csc2, int csc2_vers)
{
    struct errstat err = {0};

    /* the tags of the table are under a name of its own */
    struct dbtable *db = catalog_new_table(thedb, t->name, t->dbnum, csc2, csc2_vers, 1, &err);
    if (db == NULL) {
        logmsg(LOGMSG_ERROR, "%s: table %s version %d: %s\n", __func__, t->name, csc2_vers, err.errstr);
        return NULL;
    }
    if (catalog_load_table_meta(tran, db, t->alias)) {
        close_old_table(db);
        return NULL;
    }
    /* the current table gets this name when it is looked up (see
     * _table_alias_fallback()) */
    if (db->sqlaliasname == NULL && tpalias)
        db->sqlaliasname = strdup(tpalias);
    return db;
}

/* Open table t as llmeta names it through tran: see new_old_table() */
static struct dbtable *open_old_table(tran_type *tran, const struct catalog_table *t, const char *tpalias,
                                      const char *csc2, int csc2_vers)
{
    const char *name = t->name;
    int bdberr;

    struct dbtable *db = new_old_table(tran, t, tpalias, csc2, csc2_vers);
    if (db == NULL)
        return NULL;

    db->handle = bdb_open_snapshot(name, thedb->basedir, db->lrl, db->nix, (short *)db->ix_keylen, db->ix_dupes,
                                   db->ix_recnums, db->ix_datacopy, db->ix_datacopylen, db->ix_collattr,
                                   db->ix_nullsallowed, db->numblobs + 1, thedb->bdb_env, tran, &bdberr);
    if (db->handle == NULL) {
        logmsg(LOGMSG_ERROR, "%s: table %s: cannot open old files, bdberr %d\n", __func__, name, bdberr);
        goto err;
    }

    /* in the order startup loads them: backend_open_tran(), then
     * load_table_versions() */
    catalog_load_table_blobstripe(tran, db);
    if (catalog_load_table_options(tran, db) || catalog_load_table_versions(tran, db, 1))
        goto err;

    if (create_datacopy_array(db) || create_sqlmaster_record(db, NULL)) {
        logmsg(LOGMSG_ERROR, "%s: table %s: cannot create sql schema\n", __func__, name);
        goto err;
    }
    return db;

err:
    close_old_table(db);
    return NULL;
}

/* Table name as of a snapshot when its files do not open: sqlite knows it,
 * and a statement that uses it fails.  Not shared: it has no files to hold
 * open. */
static struct snap_table *unavailable_table(tran_type *tran, const struct catalog_table *t, const char *tpalias,
                                            const char *csc2, int csc2_vers)
{
    struct dbtable *db = new_old_table(tran, t, tpalias, csc2, csc2_vers);
    if (db == NULL)
        return NULL;
    if (create_datacopy_array(db) || create_sqlmaster_record(db, NULL)) {
        logmsg(LOGMSG_ERROR, "%s: table %s: cannot create sql schema\n", __func__, t->name);
        close_old_table(db);
        return NULL;
    }
    struct snap_table *st = calloc(1, sizeof(*st));
    if (st == NULL) {
        close_old_table(db);
        return NULL;
    }
    st->name = strdup(t->name);
    st->db = db;
    st->refs = 1;
    return st;
}

/* Return a reference to table t as llmeta names it through tran: see
 * new_old_table() */
static struct snap_table *get_old_table(tran_type *tran, const struct catalog_table *t, const char *tpalias,
                                        const char *csc2, int csc2_vers)
{
    const int dbopen_gen = bdb_get_dbopen_gen();
    const char *name = t->name, *alias = t->alias ? t->alias : tpalias;
    struct snap_table *st;

    Pthread_mutex_lock(&snap_tables_lk);
    for (st = snap_tables; st; st = st->next) {
        if (st->db->handle && strcasecmp(st->name, name) == 0 && st->dbopen_gen == dbopen_gen &&
            same_table(tran, st->db, alias, csc2) == 1) {
            st->refs++;
            break;
        }
    }
    Pthread_mutex_unlock(&snap_tables_lk);
    if (st)
        return st;

    struct dbtable *db = open_old_table(tran, t, tpalias, csc2, csc2_vers);
    if (db == NULL)
        return NULL;
    st = calloc(1, sizeof(*st));
    st->name = strdup(name);
    st->dbopen_gen = dbopen_gen;
    st->db = db;
    st->refs = 1;
    st->listed = 1;

    Pthread_mutex_lock(&snap_tables_lk);
    st->next = snap_tables;
    snap_tables = st;
    Pthread_mutex_unlock(&snap_tables_lk);

    logmsg(LOGMSG_INFO, "%s: opened table %s version %d as of a snapshot\n", __func__, name, csc2_vers);
    return st;
}

/* An open old table keeps its files open: close it when the last snapshot
 * that reads it ends, so the files can be removed */
static void put_old_table(struct snap_table *st)
{
    struct snap_table **p;

    Pthread_mutex_lock(&snap_tables_lk);
    if (--st->refs > 0) {
        Pthread_mutex_unlock(&snap_tables_lk);
        return;
    }
    if (st->listed) {
        for (p = &snap_tables; *p != st; p = &(*p)->next)
            ;
        *p = st->next;
    }
    Pthread_mutex_unlock(&snap_tables_lk);

    close_old_table(st->db);
    free(st->name);
    free(st);
}

/* A client that is still in a snapshot at exit holds its old tables open, and
 * the environment does not close with them open.  The sql threads are stopped:
 * close their files now, and leave the tables for put_old_table(), which skips
 * a table without files. */
void snap_catalog_close_all(void)
{
    Pthread_mutex_lock(&snap_tables_lk);
    for (struct snap_table *st = snap_tables; st; st = st->next) {
        if (st->db->handle) {
            bdb_close_snapshot(st->db->handle);
            st->db->handle = NULL;
        }
    }
    Pthread_mutex_unlock(&snap_tables_lk);
}

static void ref_old_table(struct snap_table *st)
{
    Pthread_mutex_lock(&snap_tables_lk);
    st->refs++;
    Pthread_mutex_unlock(&snap_tables_lk);
}

static void free_ents(struct snap_ent *ents, int nents)
{
    for (int i = 0; i < nents; i++) {
        if (ents[i].old)
            put_old_table(ents[i].old);
        free(ents[i].name);
    }
    free(ents);
}

/* Make c see the system catalog */
static void clear_catalog(struct snap_catalog *c)
{
    free_ents(c->ents, c->nents);
    c->ents = NULL;
    c->nents = 0;
    free(c->cat.dbs);
    c->cat.dbs = NULL;
    c->cat.num_dbs = 0;
    c->cat.timepart_views = NULL; /* c->views */
    catalog_clear(&c->cat);
    destroy_sqlite_master(c->master, c->nmaster);
    c->master = NULL;
    c->nmaster = 0;
    timepart_views_free(c->views);
    c->views = NULL;
    c->active = 0;
    c->id = 0;
}

void snap_catalog_free(struct snap_catalog **pcat)
{
    struct snap_catalog *c = *pcat;
    if (c == NULL)
        return;
    Pthread_mutex_lock(&snap_list_lk);
    if (c->prev)
        c->prev->next = c->next;
    else
        snap_list = c->next;
    if (c->next)
        c->next->prev = c->prev;
    free_stale(c);
    Pthread_mutex_unlock(&snap_list_lk);
    clear_catalog(c);
    free(c);
    *pcat = NULL;
}

/* 1 if the views a and b have the same names and definitions */
static int same_views(hash_t *a, hash_t *b)
{
    void *ent;
    unsigned int bkt;

    if (hash_get_num_entries(a) != hash_get_num_entries(b))
        return 0;
    for (struct dbview *v = hash_first(a, &ent, &bkt); v; v = hash_next(a, &ent, &bkt)) {
        struct dbview *w = hash_find_readonly(b, &v->view_name);
        if (w == NULL || strcmp(v->view_def, w->view_def) != 0)
            return 0;
    }
    return 1;
}

/* A rebuild of the entries of a catalog */
struct snap_build {
    struct sqlclntstate *clnt;
    timepart_views_t *views; /* as of the start LSN */
    int nents, alloc;
    struct snap_ent *ents;
};

static struct snap_ent *find_ent(struct snap_ent *ents, int nents, const char *name)
{
    for (int i = 0; i < nents; i++) {
        if (strcasecmp(ents[i].name, name) == 0)
            return &ents[i];
    }
    return NULL;
}

/* Add an entry for name, with a reference to old (NULL: no table) */
static int add_ent(struct snap_build *b, const char *name, struct snap_table *old)
{
    if (b->nents == b->alloc) {
        int n = b->alloc ? 2 * b->alloc : 8;
        struct snap_ent *ents = realloc(b->ents, n * sizeof(*ents));
        if (ents == NULL)
            goto err;
        b->ents = ents;
        b->alloc = n;
    }
    if ((b->ents[b->nents].name = strdup(name)) == NULL)
        goto err;
    b->ents[b->nents].old = old;
    b->nents++;
    return 0;
err:
    if (old)
        put_old_table(old);
    return -1;
}

/* name is the name of a table now, so the snapshot must not see it */
static int hide_live(struct snap_build *b, const char *name)
{
    struct dbtable *live = get_live_dbtable_by_name(name);
    if (live && strcasecmp(live->tablename, name) == 0)
        return add_ent(b, name, NULL);
    return 0;
}

/* The table t as of the start LSN: the current table if it is the same,
 * else an entry for the old table.  The csc2 version alone does not tell: a
 * table without instant schema change keeps version 1 through an index
 * change. */
static int snap_table(void *arg, tran_type *tran, struct catalog_table *t, const char *csc2, int csc2_vers)
{
    struct snap_build *b = arg;
    struct sqlclntstate *clnt = b->clnt;
    const char *tpalias = t->alias ? NULL : timepart_views_sqlalias(b->views, t->name);
    const char *alias = t->alias ? t->alias : tpalias;

    struct dbtable *live = get_live_dbtable_by_name(t->name);
    if (live && strcasecmp(live->tablename, t->name) == 0) {
        int same = same_table(tran, live, alias, csc2);
        if (same < 0) {
            logmsg(LOGMSG_ERROR, "%s: cannot read the files of table %s as of %u:%u\n", __func__, t->name,
                   clnt->modsnap_start_lsn_file, clnt->modsnap_start_lsn_offset);
            return -1;
        }
        if (same)
            return 0;
    }
    struct snap_table *old = get_old_table(tran, t, tpalias, csc2, csc2_vers);
    if (old == NULL) {
        logmsg(LOGMSG_ERROR, "%s: cannot open table %s as of %u:%u, a statement that uses it fails\n", __func__,
               t->name, clnt->modsnap_start_lsn_file, clnt->modsnap_start_lsn_offset);
        old = unavailable_table(tran, t, tpalias, csc2, csc2_vers);
    }
    if (old == NULL)
        return -1;
    return add_ent(b, t->name, old);
}

/* Every table as of the start LSN, as startup reads them
 * (llmeta_load_tables()) */
static int read_all_tables(tran_type *tran, struct snap_build *b)
{
    struct catalog *syscat = get_system_catalog();
    struct catalog tables = {0};
    int rc = -1;

    if (catalog_read_tables(tran, &tables, snap_table, b))
        goto done;
    /* the tables created after the start LSN */
    for (int i = 0; i < syscat->num_dbs; i++) {
        const char *name = syscat->dbs[i]->tablename;
        int found = 0;
        for (int j = 0; j < tables.ntables && !found; j++)
            found = strcasecmp(tables.tables[j].name, name) == 0;
        if (!found && add_ent(b, name, NULL))
            goto done;
    }
    rc = 0;
done:
    catalog_clear(&tables);
    return rc;
}

/* The tables names[] as of the start LSN */
static int read_tables(tran_type *tran, struct snap_build *b, char **names, int nnames)
{
    char **tnames = NULL;
    int *dbnums = NULL;
    int ntables = 0, bdberr, rc = -1;

    if (bdb_llmeta_get_tables_alloc(tran, &tnames, &dbnums, &ntables, &bdberr) || bdberr != BDBERR_NOERROR) {
        logmsg(LOGMSG_ERROR, "%s: cannot read the tables, bdberr %d\n", __func__, bdberr);
        return -1;
    }
    for (int i = 0; i < nnames; i++) {
        int j;
        for (j = 0; j < ntables; j++) {
            if (strcasecmp(tnames[j], names[i]) == 0)
                break;
        }
        if (j == ntables) { /* created after the start LSN, or gone */
            if (hide_live(b, names[i]))
                goto done;
            continue;
        }
        struct catalog_table t = {.name = tnames[j], .dbnum = dbnums[j]};
        char *csc2 = NULL;
        int version;
        if (bdb_get_table_sqlalias_tran(t.name, tran, &t.alias) < 0) {
            logmsg(LOGMSG_ERROR, "%s: cannot read the sql alias of table %s\n", __func__, t.name);
            goto done;
        }
        if (catalog_read_table_schema(tran, t.name, &csc2, &version)) {
            free(t.alias);
            goto done;
        }
        int fnrc = snap_table(b, tran, &t, csc2, version);
        free(csc2);
        free(t.alias);
        if (fnrc)
            goto done;
    }
    rc = 0;
done:
    for (int i = 0; i < ntables; i++)
        free(tnames[i]);
    free(tnames);
    free(dbnums);
    return rc;
}

/* Rebuild c from llmeta as of the start LSN: every table if full, else the
 * tables names[], and the views, time partitions and lua functions.  On
 * failure c is as it was. */
static int build_catalog(struct sqlclntstate *clnt, struct snap_catalog *c, int full, char **names, int nnames)
{
    struct snap_build b = {.clnt = clnt};
    struct catalog *syscat = get_system_catalog();
    struct catalog cat = {0};
    master_entry_t *master = NULL;
    struct dbtable **dbs = NULL;
    int ndbs = 0, nmaster = 0;
    char *tp_now = NULL;
    int rc = -1;

    tran_type *tran = NULL;
    if (gbl_test_snap_catalog_fail) {
        logmsg(LOGMSG_ERROR, "%s: test_snap_catalog_fail is set\n", __func__);
        goto done;
    }
    /* read with the locker of the statement: a tran of our own could wait
     * on a schema change that waits on a table lock of the statement, a
     * deadlock that no one sees */
    tran = curtran_gettran();
    if (tran == NULL)
        goto done;

    /* the time partitions now, before tran reads as of the start LSN */
    if (views_read_all_views_tran(tran, &tp_now) < 0) {
        logmsg(LOGMSG_ERROR, "%s: cannot read the time partitions\n", __func__);
        goto done;
    }
    bdb_tran_set_llmeta_snap(tran, clnt->modsnap_start_lsn_file, clnt->modsnap_start_lsn_offset,
                             clnt->last_checkpoint_lsn_file, clnt->last_checkpoint_lsn_offset);

    if (catalog_read_meta(tran, &cat)) {
        logmsg(LOGMSG_ERROR, "%s: cannot read the views as of %u:%u\n", __func__, clnt->modsnap_start_lsn_file,
               clnt->modsnap_start_lsn_offset);
        goto done;
    }
    if ((b.views = views_create_all_views_str(cat.timepart_str)) == NULL)
        goto done;

    /* the entries that stay: a reference of their own, so that freeing the
     * old entries keeps them open */
    if (!full) {
        for (int i = 0; i < c->nents; i++) {
            struct snap_ent *e = &c->ents[i];
            int marked = 0;
            for (int j = 0; j < nnames && !marked; j++)
                marked = strcasecmp(names[j], e->name) == 0;
            if (marked)
                continue;
            if (e->old)
                ref_old_table(e->old);
            if (add_ent(&b, e->name, e->old))
                goto done;
        }
    }
    if (full ? read_all_tables(tran, &b) : read_tables(tran, &b, names, nnames)) {
        logmsg(LOGMSG_ERROR, "%s: cannot read the tables as of %u:%u\n", __func__, clnt->modsnap_start_lsn_file,
               clnt->modsnap_start_lsn_offset);
        goto done;
    }

    /* a partition can change without a table changing (the shard list of a
     * rollout, the retention) */
    const char *tp_then = cat.timepart_str;
    int active = b.nents > 0 || (tp_then ? tp_now == NULL || strcmp(tp_then, tp_now) != 0 : tp_now != NULL) ||
                 !same_views(cat.view_hash, syscat->view_hash) ||
                 !catalog_same_lua_funcs(&cat.lua_sfuncs, &syscat->lua_sfuncs) ||
                 !catalog_same_lua_funcs(&cat.lua_afuncs, &syscat->lua_afuncs);
    if (active) {
        /* the current tables but those with an entry, then the old tables.
         * A table's dbs_idx is its index in the system catalog, not here. */
        if ((dbs = calloc(syscat->num_dbs + b.nents + 1, sizeof(*dbs))) == NULL)
            goto done;
        for (int i = 0; i < syscat->num_dbs; i++) {
            if (!find_ent(b.ents, b.nents, syscat->dbs[i]->tablename))
                dbs[ndbs++] = syscat->dbs[i];
        }
        for (int i = 0; i < b.nents; i++) {
            if (b.ents[i].old)
                dbs[ndbs++] = b.ents[i].old->db;
        }
        if ((master = create_master_entry_array(dbs, ndbs, cat.view_hash, &nmaster)) == NULL)
            goto done;
    }

    /* replace c */
    clear_catalog(c);
    c->ents = b.ents;
    c->nents = b.nents;
    b.ents = NULL;
    b.nents = 0;
    c->cat = cat;
    memset(&cat, 0, sizeof(cat));
    if (active) {
        c->cat.dbs = dbs;
        c->cat.num_dbs = ndbs;
        c->views = b.views;
        c->cat.timepart_views = b.views;
        b.views = NULL;
        dbs = NULL;
        c->master = master;
        c->nmaster = nmaster;
        master = NULL;
        c->active = 1;
        c->id = ATOMIC_ADD64(snap_seq, 1);
    } else {
        /* no entries: the system catalog is the snapshot's */
        catalog_clear(&c->cat);
    }
    rc = 0;

done:
    free_ents(b.ents, b.nents);
    timepart_views_free(b.views);
    catalog_clear(&cat);
    free(dbs);
    if (master)
        destroy_sqlite_master(master, nmaster);
    free(tp_now);
    curtran_puttran(tran);
    return rc;
}

const char snap_catalog_errmsg[] = "cannot read the tables as of the snapshot start";

/* build_catalog() reads llmeta with the curtran, which can lose a deadlock
 * to a writer: the caller releases the locks of the curtran and calls again
 * this many times before the catalog fails */
enum { BUILD_CATALOG_TRIES = 5 };

int snap_catalog_prepare(struct sqlclntstate *clnt, uint64_t *id, int tries)
{
    struct snap_catalog *c = clnt->dbtran.snap_catalog;

    *id = 0;
    if (clnt->dbtran.mode != TRANLEVEL_SNAPISOL || !clnt->modsnap_in_progress || c == NULL)
        return 0;

    Pthread_mutex_lock(&snap_list_lk);
    uint64_t gen = c->mark_gen;
    Pthread_mutex_unlock(&snap_list_lk);
    if (gen == c->built_gen) {
        if (c->failed)
            return -1;
        *id = c->id;
        return 0;
    }

    if (clnt->dbtran.cursor_tran == NULL)
        return SNAP_CATALOG_NEED_CURTRAN;

    /* take the marks */
    Pthread_mutex_lock(&snap_list_lk);
    gen = c->mark_gen;
    int full = c->full;
    char **names = c->stale;
    int nnames = c->nstale;
    c->full = 0;
    c->stale = NULL;
    c->nstale = c->stale_alloc = 0;
    Pthread_mutex_unlock(&snap_list_lk);

    int views_gen = gbl_views_gen;
    if (views_gen != c->views_gen || c->failed)
        full = 1;

    /* build with lookups that see the current tables */
    clnt->dbtran.snap_catalog = NULL;
    int rc = build_catalog(clnt, c, full, names, nnames);
    clnt->dbtran.snap_catalog = c;
    for (int i = 0; i < nnames; i++)
        free(names[i]);
    free(names);

    if (rc != 0) {
        /* the marks are gone: read everything next time */
        Pthread_mutex_lock(&snap_list_lk);
        mark_full(c);
        Pthread_mutex_unlock(&snap_list_lk);
        if (tries + 1 < BUILD_CATALOG_TRIES)
            return SNAP_CATALOG_RETRY;
        /* never read the current tables instead: they are not the tables as
         * of the start LSN.  Every statement fails until the catalog is built
         * again after the next schema change. */
        logmsg(LOGMSG_ERROR, "%s: cannot build the catalog as of %u:%u\n", __func__, clnt->modsnap_start_lsn_file,
               clnt->modsnap_start_lsn_offset);
        clear_catalog(c);
        c->failed = 1;
        Pthread_mutex_lock(&snap_list_lk);
        c->built_gen = c->mark_gen;
        Pthread_mutex_unlock(&snap_list_lk);
        return -1;
    }
    c->failed = 0;
    c->built_gen = gen;
    c->views_gen = views_gen;
    *id = c->id;
    return 0;
}

int snap_catalog_copy_rootpages(struct sqlclntstate *clnt, struct sql_thread *thd)
{
    struct snap_catalog *cat = clnt->dbtran.snap_catalog;
    return get_copy_rootpages_custom(thd, cat->master, cat->nmaster);
}

timepart_views_t *snap_catalog_views(struct sqlclntstate *clnt)
{
    struct snap_catalog *cat = clnt->dbtran.snap_catalog;
    return cat && cat->active ? cat->views : NULL;
}

int snap_catalog_find_table(const char *name, struct dbtable **db)
{
    struct sql_thread *thd = pthread_getspecific(query_info_key);
    if (thd == NULL || thd->clnt == NULL)
        return 0;
    struct snap_catalog *c = thd->clnt->dbtran.snap_catalog;
    if (c == NULL || !c->active)
        return 0;

    for (int i = 0; i < c->cat.num_dbs; i++) {
        /* a current table is in the catalog only with its sql name as of
         * the start LSN (same_table()) */
        struct dbtable *t = c->cat.dbs[i];
        if (strcasecmp(t->tablename, name) == 0 || (t->sqlaliasname && strcasecmp(t->sqlaliasname, name) == 0)) {
            *db = t;
            return 1;
        }
    }
    if (strcmp(name, COMDB2_STATIC_TABLE) == 0)
        return 0;
    *db = NULL;
    return 1;
}

struct catalog *snap_catalog_current(void)
{
    struct sql_thread *thd = pthread_getspecific(query_info_key);
    if (thd == NULL || thd->clnt == NULL)
        return NULL;
    struct snap_catalog *cat = thd->clnt->dbtran.snap_catalog;
    return cat && cat->active ? &cat->cat : NULL;
}

int snap_catalog_find_view(const char *name, struct dbview **view)
{
    struct sql_thread *thd = pthread_getspecific(query_info_key);
    if (thd == NULL || thd->clnt == NULL)
        return 0;
    struct snap_catalog *cat = thd->clnt->dbtran.snap_catalog;
    if (cat == NULL || !cat->active)
        return 0;
    *view = hash_find_readonly(cat->cat.view_hash, &name);
    return 1;
}

int snap_catalog_lua_funcs(int aggregate, void *funcs)
{
    struct sql_thread *thd = pthread_getspecific(query_info_key);
    if (thd == NULL || thd->clnt == NULL)
        return 0;
    struct snap_catalog *cat = thd->clnt->dbtran.snap_catalog;
    if (cat == NULL || !cat->active)
        return 0;
    *(listc_t *)funcs = *(listc_t *)(aggregate ? (void *)&cat->cat.lua_afuncs : (void *)&cat->cat.lua_sfuncs);
    return 1;
}

const char *snap_catalog_timepartition_name(const struct dbtable *db)
{
    struct catalog *cat = snap_catalog_current();
    if (cat == NULL)
        return db->timepartition_name;
    /* the shards as of the start LSN: an old table is no shard of a current
     * partition, and a current table may have been a shard then and not now,
     * or the other way around.  A truncate partition made from an existing
     * table names that table after its first shard in sql. */
    const char *name = timepart_views_shard_of(cat->timepart_views, db->tablename);
    if (name == NULL && db->sqlaliasname)
        name = timepart_views_shard_of(cat->timepart_views, db->sqlaliasname);
    return name;
}

const char *snap_catalog_partition_or_table_name(const struct dbtable *db)
{
    const char *name = snap_catalog_timepartition_name(db);
    return name ? name : db->tablename;
}

int snap_catalog_is_old_table(const struct dbtable *db)
{
    return db->tag_tablename != NULL;
}

int snap_catalog_table_unavailable(const struct dbtable *db)
{
    return snap_catalog_is_old_table(db) && db->handle == NULL;
}

/* in a snapshot of its own: modsnap, which keeps the logs back to its start
 * LSN (see bdb_check_modsnap_start()) */
static int in_snapshot(const struct sqlclntstate *clnt)
{
    return clnt->dbtran.mode == TRANLEVEL_SNAPISOL && clnt->modsnap_in_progress;
}

int snap_catalog_llmeta_tran(struct sqlclntstate *clnt, struct snap_llmeta_tran *t)
{
    int bdberr;

    t->tran = NULL;
    t->own = 0;
    if (!in_snapshot(clnt))
        return 0;
    /* the locker of the statement, if there is one: see build_catalog().
     * Without one, clnt holds no locks, and a tran of our own cannot wait on
     * a schema change that waits on them. */
    if (clnt->dbtran.cursor_tran)
        t->tran = curtran_gettran();
    if (t->tran == NULL) {
        if ((t->tran = bdb_tran_begin(thedb->bdb_env, NULL, &bdberr)) == NULL) {
            logmsg(LOGMSG_ERROR, "%s: cannot begin a tran, bdberr %d\n", __func__, bdberr);
            return -1;
        }
        t->own = 1;
    }
    bdb_tran_set_llmeta_snap(t->tran, clnt->modsnap_start_lsn_file, clnt->modsnap_start_lsn_offset,
                             clnt->last_checkpoint_lsn_file, clnt->last_checkpoint_lsn_offset);
    return 0;
}

void snap_catalog_put_llmeta_tran(struct snap_llmeta_tran *t)
{
    int bdberr;

    if (t->tran == NULL)
        return;
    if (t->own)
        bdb_tran_abort(thedb->bdb_env, t->tran, &bdberr);
    else
        curtran_puttran(t->tran);
    t->tran = NULL;
}

void snap_catalog_llmeta_lsn(const struct sqlclntstate *clnt, uint32_t *file, uint32_t *offset)
{
    *file = *offset = 0;
    if (in_snapshot(clnt)) {
        *file = clnt->modsnap_start_lsn_file;
        *offset = clnt->modsnap_start_lsn_offset;
    }
}
