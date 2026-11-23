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

#include <inttypes.h>

#include "comdb2.h"
#include "tag.h"
#include "macc_glue.h"
#include "comdb2_atomic.h"
#include "gen_shard.h"
#include "catalog.h"
#include "views.h"
#include "sqlglue.h"
#include <bdb_api.h>
#include <ctrace.h>
#include <logmsg.h>
#include <sys_wrap.h>
#include <plhash_glue.h>

extern pthread_mutex_t csc2_subsystem_mtx;

static uint64_t private_tags_seq;

int catalog_read_table_schema(tran_type *tran, const char *name, char **csc2, int *version)
{
    int bdberr;

    *csc2 = NULL;
    if (bdb_get_csc2_highest(tran, name, version, &bdberr) || bdberr != BDBERR_NOERROR) {
        logmsg(LOGMSG_ERROR, "%s: cannot read the schema version of table %s, bdberr %d\n", __func__, name, bdberr);
        return -1;
    }
    if (get_csc2_file_tran(name, *version, csc2, NULL, tran)) {
        logmsg(LOGMSG_ERROR, "%s: cannot read schema version %d of table %s\n", __func__, *version, name);
        return -1;
    }
    return 0;
}

struct dbtable *catalog_new_table(struct dbenv *dbenv, const char *name, int dbnum, const char *csc2, int version,
                                  int private_tags, struct errstat *err)
{
    char tagname[MAXTABLELEN];
    struct dbtable *db;

    if (private_tags)
        snprintf(tagname, sizeof(tagname), "$snap%" PRIu64, ATOMIC_ADD64(private_tags_seq, 1));

    /* the existing tables were checked when they were made: allow what a
     * new table cannot have */
    Pthread_mutex_lock(&csc2_subsystem_mtx);
    db = create_new_dbtable(dbenv, private_tags ? tagname : name, (char *)csc2, dbnum, 0 /* sc_alt_tablename */,
                            1 /* allow_ull */, 0 /* no_side_effects */, err);
    Pthread_mutex_unlock(&csc2_subsystem_mtx);
    if (db == NULL)
        return NULL;

    if (private_tags) {
        db->tag_tablename = db->tablename;
        db->tablename = strdup(name);
    }
    db->schema_version = version;
    return db;
}

int catalog_load_table_meta(tran_type *tran, struct dbtable *db, const char *alias)
{
    if (alias) {
        free(db->sqlaliasname);
        if ((db->sqlaliasname = strdup(alias)) == NULL)
            return -1;
        logmsg(LOGMSG_INFO, "%s: found table %s alias %s\n", __func__, db->tablename, alias);

        /* A shard of a partitioned table has the partition name as an alias.
         * Read the sharded table metadata.  A time partition shard has none. */
        if (gen_shard_update_inmem_db(tran, db, db->sqlaliasname))
            logmsg(LOGMSG_USER, "NOT UPDATING SHARD METADATA FOR TABLE %s\n", db->tablename);
    }
    return 0;
}

void catalog_free_table_meta(struct dbtable *db)
{
    for (uint32_t i = 0; db->dbnames && i < db->numdbs; i++)
        free(db->dbnames[i]);
    for (uint32_t i = 0; db->shardnames && i < db->numdbs; i++)
        free(db->shardnames[i]);
    for (uint32_t i = 0; db->columns && i < db->numcols; i++)
        free(db->columns[i]);
    free(db->dbnames);
    free(db->shardnames);
    free(db->columns);
    db->dbnames = db->shardnames = db->columns = NULL;
    db->numdbs = db->numcols = 0;
}

void catalog_load_table_skipscan(tran_type *tran, struct dbtable *db)
{
    char *str = NULL;

    if (db->dbtype != DBTYPE_TAGGED_TABLE)
        return;
    if (bdb_get_table_parameter_tran(db->tablename, "disableskipscan", &str, tran) != 0) {
        db->disableskipscan = 0;
        return;
    }
    db->disableskipscan = (strncmp(str, "true", 4) == 0);
    free(str);
}

int catalog_load_table_options(tran_type *tran, struct dbtable *db)
{
    int compress = 0, compress_blobs = 0, datacopy_odh = 0;

    if (get_db_odh_tran(db, &db->odh, tran) != 0 || db->odh == 0) {
        /* no odh in llmeta, or odh off */
        db->odh = 0;
        db->inplace_updates = 0;
        db->instant_schema_change = 0;
    } else {
        get_db_compress_tran(db, &compress, tran);
        get_db_compress_blobs_tran(db, &compress_blobs, tran);
        get_db_instant_schema_change_tran(db, &db->instant_schema_change, tran);
        get_db_inplace_updates_tran(db, &db->inplace_updates, tran);
        get_db_datacopy_odh_tran(db, &datacopy_odh, tran);
    }
    catalog_load_table_skipscan(tran, db);

    /* now tell bdb what the flags are - CRUCIAL that this is done before
     * any records are read/written from/to the table */
    set_bdb_option_flags(db, db->odh, db->inplace_updates, db->instant_schema_change, db->schema_version, compress,
                         compress_blobs, datacopy_odh);

    ctrace("Table %s  "
           "ver %d  "
           "odh %s  "
           "isc %s  "
           "odh_datacopy %s  "
           "ipu %s "
           "alias %s",
           db->tablename, db->schema_version, db->odh ? "yes" : "no", db->instant_schema_change ? "yes" : "no",
           datacopy_odh ? "yes" : "no", db->inplace_updates ? "yes" : "no",
           db->sqlaliasname ? db->sqlaliasname : "<none>");
    return 0;
}

void catalog_load_table_blobstripe(tran_type *tran, struct dbtable *db)
{
    if (!gbl_blobstripe)
        return;
    if (get_blobstripe_genid_tran(db, &db->blobstripe_genid, tran) == 0) {
        bdb_set_blobstripe_genid(db->handle, db->blobstripe_genid);
        ctrace("blobstripe genid 0x%llx for table %s\n", db->blobstripe_genid, db->tablename);
    } else {
        ctrace("no blobstripe genid for table %s\n", db->tablename);
    }
}

int catalog_load_table_versions(tran_type *tran, struct dbtable *db, int versioned)
{
    if (versioned && load_csc2_versions(db, tran)) {
        logmsg(LOGMSG_ERROR, "%s: cannot load the schema versions of table %s\n", __func__, db->tablename);
        return -1;
    }
    update_dbstore(db);
    db->tableversion = table_version_select(db, tran);
    if (db->tableversion == -1)
        logmsg(LOGMSG_ERROR, "%s: cannot read the table version of table %s\n", __func__, db->tablename);
    return 0;
}

int catalog_read_meta(tran_type *tran, struct catalog *cat)
{
    /* the time partitions: a partition can change without a table changing
     * (the shard list of a rollout, the retention) */
    if (views_read_all_views_tran(tran, &cat->timepart_str) < 0) {
        logmsg(LOGMSG_ERROR, "%s: cannot read the time partitions\n", __func__);
        return -1;
    }
    if ((cat->view_hash = llmeta_read_views(tran)) == NULL) {
        logmsg(LOGMSG_ERROR, "%s: cannot read the views\n", __func__);
        return -1;
    }
    /* as llmeta_load_lua_sfuncs() and llmeta_load_lua_afuncs() read them */
    int bdberr;
    listc_init(&cat->lua_sfuncs, offsetof(struct lua_func_t, lnk));
    listc_init(&cat->lua_afuncs, offsetof(struct lua_func_t, lnk));
    cat->lua_funcs_init = 1;
    if (bdb_llmeta_get_lua_sfuncs_tran(tran, &cat->lua_sfuncs, &bdberr) ||
        bdb_llmeta_get_lua_afuncs_tran(tran, &cat->lua_afuncs, &bdberr)) {
        logmsg(LOGMSG_ERROR, "%s: cannot read the lua functions, bdberr %d\n", __func__, bdberr);
        return -1;
    }
    return 0;
}

static void free_lua_funcs(listc_t *list)
{
    struct lua_func_t *f;
    while ((f = listc_rtl(list)) != NULL) {
        free(f->name);
        free(f);
    }
}

int catalog_same_lua_funcs(void *a, void *b)
{
    listc_t *la = a, *lb = b;
    struct lua_func_t *f, *g;

    if (listc_size(la) != listc_size(lb))
        return 0;
    LISTC_FOR_EACH(la, f, lnk)
    {
        int found = 0;
        LISTC_FOR_EACH(lb, g, lnk)
        {
            if (strcmp(f->name, g->name) == 0) {
                found = f->flags == g->flags;
                break;
            }
        }
        if (!found)
            return 0;
    }
    return 1;
}

int catalog_read_tables(tran_type *tran, struct catalog *cat, catalog_table_fn fn, void *arg)
{
    char **names = NULL;
    int *dbnums = NULL;
    int ntables = 0, bdberr, rc = -1;

    if (bdb_llmeta_get_tables_alloc(tran, &names, &dbnums, &ntables, &bdberr) || bdberr != BDBERR_NOERROR) {
        logmsg(LOGMSG_ERROR, "%s: cannot read the tables, bdberr %d\n", __func__, bdberr);
        return -1;
    }
    if (ntables && (cat->tables = calloc(ntables, sizeof(*cat->tables))) == NULL)
        goto done;

    for (int i = 0; i < ntables; i++) {
        struct catalog_table *t = &cat->tables[i];
        char *csc2 = NULL;
        int version;

        t->name = names[i];
        names[i] = NULL;
        t->dbnum = dbnums[i];
        cat->ntables++;

        if (bdb_get_table_sqlalias_tran(t->name, tran, &t->alias) < 0) {
            logmsg(LOGMSG_ERROR, "%s: cannot read the sql alias of table %s\n", __func__, t->name);
            goto done;
        }
        if (catalog_read_table_schema(tran, t->name, &csc2, &version))
            goto done;
        int fnrc = fn(arg, tran, t, csc2, version);
        free(csc2);
        if (fnrc)
            goto done;
    }
    rc = 0;

done:
    for (int i = 0; i < ntables; i++)
        free(names[i]);
    free(names);
    free(dbnums);
    return rc;
}

void catalog_clear(struct catalog *cat)
{
    for (int i = 0; i < cat->ntables; i++) {
        free(cat->tables[i].name);
        free(cat->tables[i].alias);
    }
    free(cat->tables);
    cat->tables = NULL;
    cat->ntables = 0;
    if (cat->view_hash)
        free_view_hash(cat->view_hash);
    cat->view_hash = NULL;
    free(cat->timepart_str);
    cat->timepart_str = NULL;
    if (cat->lua_funcs_init) {
        free_lua_funcs((listc_t *)&cat->lua_sfuncs);
        free_lua_funcs((listc_t *)&cat->lua_afuncs);
        cat->lua_funcs_init = 0;
    }
}
