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
 * The catalog of such a snapshot is read from llmeta as of the start LSN.  A
 * table whose csc2 version and file versions are the same now is the current
 * table.  Any other table is opened again from its csc2 and its files as of
 * the start LSN: the files of a dropped or rebuilt table stay on disk until
 * the log that removed them is deleted, and the snapshot holds that log.  A
 * table created after the start LSN is not in the catalog.
 *
 * A snapshot never reads the current tables in place of the tables as of
 * its start LSN.  If llmeta cannot be read as of the start LSN, every
 * statement of the snapshot fails (snap_catalog_prepare() returns an error).
 * The snapshot cannot start if the logs no longer reach back to its start
 * LSN (bdb_check_modsnap_start()), and once it starts, log deletion keeps
 * them.  So the catalog is exact, and it needs no schema change history: it
 * compares llmeta as of the start LSN with llmeta now.  That takes two
 * things: everything a read depends on is in llmeta and compared here, and
 * every change to it calls snap_catalog_schema_changed().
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
};

/* The tables of a snapshot: what llmeta named at the start LSN
 * (catalog_read_meta(), catalog_read_tables()).  Each table is the current
 * table (priv NULL) or an old table (priv: its struct snap_table), and its
 * alias is its sql name, from llmeta or from its time partition. */
struct snap_catalog {
    uint64_t id;
    int64_t sc_gen;  /* sc_gen when built */
    int dbopen_gen;
    int failed;      /* the tables as of the start LSN cannot be read */
    int active;      /* 0: the snapshot sees the current tables */
    struct catalog cat;
    master_entry_t *master;
    int nmaster;
    timepart_views_t *views; /* the time partitions, from cat.timepart_str */
};

/* every committed schema change is before sc_lsn; unknown while
 * sc_lsn_known is 0 */
static pthread_mutex_t sc_lsn_lk = PTHREAD_MUTEX_INITIALIZER;
static int sc_lsn_known;
static unsigned int sc_lsn_file, sc_lsn_offset;
static int64_t sc_gen = 1;

static pthread_mutex_t snap_tables_lk = PTHREAD_MUTEX_INITIALIZER;
static struct snap_table *snap_tables;
static uint64_t snap_seq;

void snap_catalog_schema_changed(void)
{
    Pthread_mutex_lock(&sc_lsn_lk);
    sc_lsn_known = 0;
    sc_gen++;
    Pthread_mutex_unlock(&sc_lsn_lk);
}

/* Return 1 if a schema change may have committed after the LSN.  Call with
 * the schema lock held for read: a schema change that made sc_lsn unknown
 * committed before it released the lock, so the end of the log is after
 * it. */
static int sc_after_lsn(uint32_t file, uint32_t offset, int64_t *gen)
{
    Pthread_mutex_lock(&sc_lsn_lk);
    if (!sc_lsn_known) {
        bdb_get_current_lsn(thedb->bdb_env, &sc_lsn_file, &sc_lsn_offset);
        sc_lsn_known = 1;
    }
    int after = file < sc_lsn_file || (file == sc_lsn_file && offset < sc_lsn_offset);
    *gen = sc_gen;
    Pthread_mutex_unlock(&sc_lsn_lk);
    return after;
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
        if (strcasecmp(st->name, name) == 0 && st->dbopen_gen == dbopen_gen &&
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

    if (st->db->handle == NULL) { /* unavailable_table(): not on the list */
        close_old_table(st->db);
        free(st->name);
        free(st);
        return;
    }

    Pthread_mutex_lock(&snap_tables_lk);
    if (--st->refs > 0) {
        Pthread_mutex_unlock(&snap_tables_lk);
        return;
    }
    for (p = &snap_tables; *p != st; p = &(*p)->next)
        ;
    *p = st->next;
    Pthread_mutex_unlock(&snap_tables_lk);

    close_old_table(st->db);
    free(st->name);
    free(st);
}

/* Make cat the current tables */
static void clear_catalog(struct snap_catalog *cat)
{
    for (int i = 0; i < cat->cat.ntables; i++) {
        if (cat->cat.tables[i].priv)
            put_old_table(cat->cat.tables[i].priv);
    }
    free(cat->cat.dbs);
    cat->cat.dbs = NULL;
    cat->cat.num_dbs = 0;
    cat->cat.timepart_views = NULL; /* cat->views */
    catalog_clear(&cat->cat);
    cat->active = 0;
    destroy_sqlite_master(cat->master, cat->nmaster);
    cat->master = NULL;
    cat->nmaster = 0;
    timepart_views_free(cat->views);
    cat->views = NULL;
}

void snap_catalog_free(struct snap_catalog **pcat)
{
    struct snap_catalog *cat = *pcat;
    if (cat == NULL)
        return;
    clear_catalog(cat);
    free(cat);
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

struct snap_build {
    struct sqlclntstate *clnt;
    struct snap_catalog *cat;
    int changed; /* a table is not the current table */
    int nlive;   /* the tables that are */
};

/* The table t as of the start LSN: the current table if it is the same,
 * else the old table */
static int snap_table(void *arg, tran_type *tran, struct catalog_table *t, const char *csc2, int csc2_vers)
{
    struct snap_build *b = arg;
    struct sqlclntstate *clnt = b->clnt;
    const char *tpalias = t->alias ? NULL : timepart_views_sqlalias(b->cat->views, t->name);
    const char *alias = t->alias ? t->alias : tpalias;

    struct dbtable *live = get_live_dbtable_by_name(t->name);
    int same = 0;
    if (live && strcasecmp(live->tablename, t->name) == 0 && (same = same_table(tran, live, alias, csc2)) != 0) {
        if (same < 0) {
            logmsg(LOGMSG_ERROR, "%s: cannot read the files of table %s as of %u:%u\n", __func__, t->name,
                   clnt->modsnap_start_lsn_file, clnt->modsnap_start_lsn_offset);
            return -1;
        }
        t->db = live;
        b->nlive++;
    } else {
        b->changed = 1;
        struct snap_table *old = get_old_table(tran, t, tpalias, csc2, csc2_vers);
        if (old == NULL) {
            logmsg(LOGMSG_ERROR, "%s: cannot open table %s as of %u:%u, a statement that uses it fails\n",
                   __func__, t->name, clnt->modsnap_start_lsn_file, clnt->modsnap_start_lsn_offset);
            old = unavailable_table(tran, t, tpalias, csc2, csc2_vers);
        }
        if (old == NULL)
            return -1;
        t->priv = old;
        t->db = old->db;
    }
    /* the sql name the snapshot looks the table up by */
    if (tpalias && (t->alias = strdup(tpalias)) == NULL)
        return -1;
    return 0;
}

static int build_catalog(struct sqlclntstate *clnt, struct snap_catalog *cat)
{
    struct snap_build b = {.clnt = clnt, .cat = cat};
    struct catalog *syscat = get_system_catalog();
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

    /* what llmeta names as of the start LSN, read as startup reads it
     * (llmeta_load_tables()) */
    if (catalog_read_meta(tran, &cat->cat)) {
        logmsg(LOGMSG_ERROR, "%s: cannot read the views as of %u:%u\n", __func__, clnt->modsnap_start_lsn_file,
               clnt->modsnap_start_lsn_offset);
        goto done;
    }
    /* a partition can change without a table changing (the shard list of a
     * rollout, the retention) */
    const char *tp_then = cat->cat.timepart_str;
    if (tp_then ? tp_now == NULL || strcmp(tp_then, tp_now) != 0 : tp_now != NULL)
        b.changed = 1;
    if ((cat->views = views_create_all_views_str(tp_then)) == NULL)
        goto done;

    if (catalog_read_tables(tran, &cat->cat, snap_table, &b)) {
        logmsg(LOGMSG_ERROR, "%s: cannot read the tables as of %u:%u\n", __func__, clnt->modsnap_start_lsn_file,
               clnt->modsnap_start_lsn_offset);
        goto done;
    }

    /* tables created after the start LSN */
    if (b.nlive != syscat->num_dbs)
        b.changed = 1;
    if (!same_views(cat->cat.view_hash, syscat->view_hash))
        b.changed = 1;
    /* sqlite registers the lua sql functions of the catalog (get_sfuncs()) */
    if (!catalog_same_lua_funcs(&cat->cat.lua_sfuncs, &syscat->lua_sfuncs) ||
        !catalog_same_lua_funcs(&cat->cat.lua_afuncs, &syscat->lua_afuncs))
        b.changed = 1;

    if (b.changed) {
        /* the tables and time partitions get_system_catalog() gives the snapshot's
         * statements.  A table's dbs_idx is its index in the system catalog,
         * not here. */
        int ntables = cat->cat.ntables;
        if (ntables && (cat->cat.dbs = calloc(ntables, sizeof(*cat->cat.dbs))) == NULL)
            goto done;
        for (int i = 0; i < ntables; i++)
            cat->cat.dbs[i] = cat->cat.tables[i].db;
        cat->cat.num_dbs = ntables;
        cat->cat.timepart_views = cat->views;
        cat->master = create_master_entry_array(cat->cat.dbs, ntables, cat->cat.view_hash, &cat->nmaster);
        if (cat->master == NULL)
            goto done;
        cat->active = 1;
    } else {
        clear_catalog(cat);
    }
    rc = 0;

done:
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
    struct snap_catalog *cat = clnt->dbtran.snap_catalog;
    int64_t gen;

    *id = 0;
    if (clnt->dbtran.mode != TRANLEVEL_SNAPISOL || !clnt->modsnap_in_progress)
        return 0;
    if (!sc_after_lsn(clnt->modsnap_start_lsn_file, clnt->modsnap_start_lsn_offset, &gen))
        return 0;

    if (cat && cat->sc_gen == gen && cat->dbopen_gen == bdb_get_dbopen_gen()) {
        if (cat->failed)
            return -1;
        *id = cat->active ? cat->id : 0;
        return 0;
    }

    if (clnt->dbtran.cursor_tran == NULL)
        return SNAP_CATALOG_NEED_CURTRAN;

    /* build without the old catalog, so lookups see the current tables; free
     * it after, so the old tables both use stay open */
    clnt->dbtran.snap_catalog = NULL;
    struct snap_catalog *newcat = calloc(1, sizeof(*newcat));
    if (newcat == NULL) {
        logmsg(LOGMSG_ERROR, "%s: out of memory for the catalog as of %u:%u\n", __func__,
               clnt->modsnap_start_lsn_file, clnt->modsnap_start_lsn_offset);
        snap_catalog_free(&cat);
        return -1;
    }
    newcat->id = ATOMIC_ADD64(snap_seq, 1);
    newcat->sc_gen = gen;
    newcat->dbopen_gen = bdb_get_dbopen_gen();
    if (build_catalog(clnt, newcat) != 0) {
        if (tries + 1 < BUILD_CATALOG_TRIES) {
            snap_catalog_free(&newcat);
            clnt->dbtran.snap_catalog = cat;
            return SNAP_CATALOG_RETRY;
        }
        /* never read the current tables instead: they are not the tables as
         * of the start LSN.  Every statement fails until the catalog is built
         * again after the next schema change. */
        logmsg(LOGMSG_ERROR, "%s: cannot build the catalog as of %u:%u\n", __func__, clnt->modsnap_start_lsn_file,
               clnt->modsnap_start_lsn_offset);
        clear_catalog(newcat);
        newcat->failed = 1;
    }
    snap_catalog_free(&cat);
    clnt->dbtran.snap_catalog = newcat;
    if (newcat->failed)
        return -1;
    if (newcat->active)
        *id = newcat->id;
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
    struct snap_catalog *cat = thd->clnt->dbtran.snap_catalog;
    if (cat == NULL || !cat->active)
        return 0;

    for (int i = 0; i < cat->cat.ntables; i++) {
        struct catalog_table *t = &cat->cat.tables[i];
        if (strcasecmp(t->name, name) == 0 || (t->alias && strcasecmp(t->alias, name) == 0)) {
            *db = t->priv ? ((struct snap_table *)t->priv)->db : get_live_dbtable_by_name(t->name);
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
