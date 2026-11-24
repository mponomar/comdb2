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

#ifndef INCLUDED_CATALOG_H
#define INCLUDED_CATALOG_H

/*
 * Loading a table from llmeta and the meta table.  The database loads its
 * tables with these at startup and when it reloads them, and a snapshot loads
 * the tables as of its start LSN with them (snap_catalog.c), through a tran
 * that reads as of that LSN.  Whatever a table gets from llmeta, it gets here,
 * so the two cannot load a table differently.
 *
 * A table is loaded in the order startup needs: its definition, then its
 * files (which the caller opens: the current tables for writing, an old
 * table for snapshot reads), then, once the meta table is open, its options
 * and its older schema versions.
 */

#include <bdb_api.h>
#include <pthread.h>
#include <plhash_glue.h>
#include <list.h>

struct dbenv;
struct dbtable;
struct errstat;
struct lua_func_t;

/*
 * What llmeta names through a tran: the tables, the views and the time
 * partitions.  catalog_read_meta() reads the views and the time partitions,
 * then catalog_read_tables() reads the tables and has a loader make each.
 */
struct catalog_table {
    char *name;
    int dbnum;
    char *alias;        /* its sql name, if not name: the loader may set it */
    struct dbtable *db; /* what the loader made */
    void *priv;         /* the loader's */
};

/*
 * A catalog: the db objects code runs against.  The system catalog
 * (thedb->cat) is the current one; startup builds it and schema change
 * changes it in place.  A snapshot's catalog is what llmeta named as of its
 * start LSN (snap_catalog.c).
 *
 * tables, timepart_str: what catalog_read_meta() and catalog_read_tables()
 * read; startup moves the tables into dbs and the hashes.  dbs, the hashes,
 * the queues and timepart_views are filled in the system catalog only, for
 * now.
 */
struct timepart_views;
struct catalog {
    int ntables;
    struct catalog_table *tables; /* in llmeta order */
    hash_t *view_hash;            /* the views */
    char *timepart_str;           /* the time partitions, serialized; NULL: none */
    int lua_funcs_init;           /* the lists below are initialized */
    LISTC_T(struct lua_func_t) lua_sfuncs; /* the lua sql functions: scalar */
    LISTC_T(struct lua_func_t) lua_afuncs; /* and aggregate */

    /* the tables; a table's dbs_idx is its index in dbs */
    int num_dbs;
    struct dbtable **dbs;
    hash_t *db_hash;       /* the tables by name */
    hash_t *sqlalias_hash; /* and by sql alias */
    pthread_rwlock_t lk;   /* the system catalog: dbs, num_dbs and the hashes above */

    /* the queues */
    int num_qdbs;
    struct dbtable **qdbs;
    hash_t *qdb_hash;

    struct timepart_views *timepart_views; /* the time partitions */
};

/* The catalog of the running code: its snapshot's, if the thread runs a
 * statement of a snapshot that has a catalog of its own (snap_catalog.c),
 * else the system catalog.  Code that must see the current objects, also in
 * a snapshot, uses get_system_catalog(): schema change, startup, the block
 * processor, anything indexed by dbs_idx, and the live state (metrics). */
struct catalog *get_catalog(void);
struct catalog *get_system_catalog(void);

/* 1 if the lua sql functions a and b have the same names and flags */
int catalog_same_lua_funcs(void *a, void *b);

int catalog_read_meta(tran_type *tran, struct catalog *cat);

/* Make t->db, from the schema csc2 of version version: 0 on success */
typedef int (*catalog_table_fn)(void *arg, tran_type *tran, struct catalog_table *t, const char *csc2, int version);

/* Read the tables into cat, and have fn make each.  On failure, cat has the
 * tables read so far. */
int catalog_read_tables(tran_type *tran, struct catalog *cat, catalog_table_fn fn, void *arg);

/* Free what catalog_read_meta() and catalog_read_tables() read, but not the
 * tables the loader made: the caller owns them */
void catalog_clear(struct catalog *cat);

/* The highest csc2 version of table name and its text, which the caller
 * frees */
int catalog_read_table_schema(tran_type *tran, const char *name, char **csc2, int *version);

/* A table from its csc2 version, without files.  private_tags: register its
 * tags under a name of its own, so they do not replace the tags of the
 * current table of that name; db->tag_tablename is that name. */
struct dbtable *catalog_new_table(struct dbenv *dbenv, const char *name, int dbnum, const char *csc2, int version,
                                  int private_tags, struct errstat *err);

/* The llmeta settings of db that do not need its files: its sql alias
 * (alias, as catalog_read_tables() read it) and, for a shard, the metadata of
 * its sharded table */
int catalog_load_table_meta(tran_type *tran, struct dbtable *db, const char *alias);

/* The options of db, from the meta table: ondisk header, compression,
 * instant schema change, inplace updates, skipscan.  Tells bdb, so call
 * before reading db. */
int catalog_load_table_options(tran_type *tran, struct dbtable *db);

/* The genid of the blobstripe conversion of db, to find older blobs */
void catalog_load_table_blobstripe(tran_type *tran, struct dbtable *db);

/* The older schema versions of db (versioned: with instant schema change,
 * the records keep the version they were written in), its dbstore and its
 * table version */
int catalog_load_table_versions(tran_type *tran, struct dbtable *db, int versioned);

void catalog_load_table_skipscan(tran_type *tran, struct dbtable *db);

#endif
