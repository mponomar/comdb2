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

#ifndef INCLUDED_SNAP_CATALOG_H
#define INCLUDED_SNAP_CATALOG_H

#include <stdint.h>

struct dbtable;
struct dbview;
struct sqlclntstate;
struct sql_thread;
struct snap_catalog;
struct catalog;
struct timepart_views;
struct tran_tag;

/* The catalog of a modsnap snapshot of clnt, which sees the system catalog
 * until a schema change marks it.  Call before the snapshot picks its start
 * LSN, so that no change after the start LSN misses it; it is freed with
 * snap_catalog_free().  Returns 0, or -1 if out of memory. */
int snap_catalog_register(struct sqlclntstate *clnt);

/* The snapshot of clnt has its start LSN.  Call with the schema lock held
 * for read.  A start LSN older than this node's state (AS OF, a hasql retry,
 * a durable LSN behind the applied commits) may be before a schema change
 * that marked the catalogs before this one was registered. */
void snap_catalog_started(struct sqlclntstate *clnt);

/* Mark what a schema change changes on the catalog of every snapshot: then
 * each reads it from llmeta as of its start LSN at its next statement.  Mark
 * with the schema lock held for write until the change commits, or after
 * the commit.  Marking more than changed only costs a read.  A mark also
 * forgets the LSN of the last schema change, until
 * snap_catalog_sc_committed() gives it. */
/* the tables of these names (NULL: none), and the views and lua functions */
void snap_catalog_mark_tables(const char *name1, const char *name2);
/* the views and lua functions */
void snap_catalog_mark_meta(void);
/* everything */
void snap_catalog_mark_all(void);
/* what a schema change of this scdone type (scdone_t) changes, given the
 * name of its table and, for a rename, the new name */
void snap_catalog_mark_scdone(int type, const char *table, const char *newname);

/* The schema change marked under the schema write lock committed at this
 * LSN, the commit LSN a snapshot that starts after it starts from.  Call
 * before releasing the lock.  Without it, the first snapshot to start after
 * the change takes the commit LSN at that time, which can be later: a
 * snapshot whose start LSN is between the two reads all its tables. */
void snap_catalog_sc_committed(unsigned int file, unsigned int offset);

/* Make clnt->dbtran.snap_catalog the tables as of the modsnap start LSN.
 * Sets *id to the id of the catalog, or to 0 if the snapshot sees the
 * current tables.  Call with the schema lock held for read.  Returns 0, or:
 *   SNAP_CATALOG_NEED_CURTRAN: the catalog is read with the curtran, and
 *       clnt has none: get one and call again
 *   SNAP_CATALOG_RETRY: the catalog could not be read, maybe for a deadlock:
 *       release the locks of the curtran (recover_deadlock()) and call again
 *       with tries, the number of SNAP_CATALOG_RETRY so far
 *   -1: the tables as of the start LSN cannot be read: the statement must
 *       fail (see snap_catalog_errmsg) */
enum { SNAP_CATALOG_NEED_CURTRAN = 1, SNAP_CATALOG_RETRY = 2 };
int snap_catalog_prepare(struct sqlclntstate *clnt, uint64_t *id, int tries);

extern const char snap_catalog_errmsg[];

/* Copy the sqlite_master entries of the catalog of clnt to thd */
int snap_catalog_copy_rootpages(struct sqlclntstate *clnt, struct sql_thread *thd);

/* The time partitions of the catalog of clnt, or NULL if the snapshot sees
 * the current ones */
struct timepart_views *snap_catalog_views(struct sqlclntstate *clnt);

/* Return 1 and set *db (NULL: no such table) if the snapshot of the current
 * sql thread sees its own tables; return 0 if it sees the current tables. */
int snap_catalog_find_table(const char *name, struct dbtable **db);

/* The catalog of the thread's snapshot, if it has one of its own; NULL: the
 * snapshot sees the system catalog, or none */
struct catalog *snap_catalog_current(void);

/* Return 1 and set *view (NULL: no such view) if the snapshot of the current
 * sql thread sees its own views; return 0 if it sees the current views. */
int snap_catalog_find_view(const char *name, struct dbview **view);

/* The lua sql functions (aggregate or scalar) of the catalog of the snapshot
 * on this thread into the listc_t funcs: 0 if it sees the current ones */
int snap_catalog_lua_funcs(int aggregate, void *funcs);

/* The name of the time partition that table db is a shard of, as the
 * snapshot of the current sql thread sees it (db->timepartition_name if it
 * sees the current partitions); NULL: none.  Valid until its next statement
 * builds the catalog again. */
const char *snap_catalog_timepartition_name(const struct dbtable *db);

/* The partition that db is a shard of (snap_catalog_timepartition_name()),
 * else the name of db */
const char *snap_catalog_partition_or_table_name(const struct dbtable *db);

/* 1 if db is a table as a snapshot saw it before a schema change */
int snap_catalog_is_old_table(const struct dbtable *db);

/* 1 if db is a table as a snapshot saw it, and its files are gone (for
 * example, removed by "delfiles"): a statement that uses it must fail */
int snap_catalog_table_unavailable(const struct dbtable *db);

void snap_catalog_free(struct snap_catalog **cat);

/* At exit, before the environment closes: close the files of every old table
 * that a snapshot still holds */
void snap_catalog_close_all(void);

/* A tran that reads llmeta as clnt should see it: as of the start LSN of its
 * snapshot, or the current llmeta (tran NULL) when clnt is not in one.  For
 * what is read from llmeta outside the catalog, such as the source of a
 * stored procedure. */
struct snap_llmeta_tran {
    struct tran_tag *tran;
    int own; /* tran is not the curtran of clnt */
};
int snap_catalog_llmeta_tran(struct sqlclntstate *clnt, struct snap_llmeta_tran *t);
void snap_catalog_put_llmeta_tran(struct snap_llmeta_tran *t);

/* The LSN snap_catalog_llmeta_tran() reads llmeta as of for clnt: its
 * snapshot start, or 0:0 for the current llmeta.  To tell whether what was
 * read earlier is still what clnt should see. */
void snap_catalog_llmeta_lsn(const struct sqlclntstate *clnt, uint32_t *file, uint32_t *offset);

#endif
