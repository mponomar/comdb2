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

struct dbenv;
struct dbtable;
struct errstat;

/* The highest csc2 version of table name and its text, which the caller
 * frees */
int catalog_read_table_schema(tran_type *tran, const char *name, char **csc2, int *version);

/* A table from its csc2 version, without files.  private_tags: register its
 * tags under a name of its own, so they do not replace the tags of the
 * current table of that name; db->tag_tablename is that name. */
struct dbtable *catalog_new_table(struct dbenv *dbenv, const char *name, int dbnum, const char *csc2, int version,
                                  int private_tags, struct errstat *err);

/* The llmeta settings of db that do not need its files: its sql alias and,
 * for a shard, the metadata of its sharded table */
int catalog_load_table_meta(tran_type *tran, struct dbtable *db);

/* Free what catalog_load_table_meta() read into db, except its alias, which
 * freedb() frees.  freedb() leaves the shard metadata: a schema change can
 * copy a dbtable, and the copies share it. */
void catalog_free_table_meta(struct dbtable *db);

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
