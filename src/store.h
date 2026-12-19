/* Store: maps the in-memory catalog to the page file (docs/STORAGE.md).
 * The catalog is one record (rowid 1) of a catalog B+tree whose root is
 * the pager root; each table's rows live in their own B+tree keyed by
 * rowid. Opening loads every table into memory; a commit rewrites the
 * trees of tables marked dirty (Table.dirty) and the catalog record.
 *
 * Ownership: the Db owns its Pager (db->pager, closed by store_close). */
#ifndef MINIDB_STORE_H
#define MINIDB_STORE_H

#include <stdbool.h>
#include <stddef.h>

#include "error.h"

typedef struct Db Db;

/* Opens db->path and loads everything. false with a message in errbuf. */
bool store_open(Db *db, char *errbuf, size_t errlen);
/* Makes the current in-memory state durable (no-op without a file or
 * when nothing changed). false with err set if writing failed. */
bool store_commit(Db *db, DbError *err);
/* Forgets changes since the last commit (ROLLBACK): clears dirty flags. */
void store_forget(Db *db);
void store_close(Db *db);
/* Writes the branch list (after CREATE / DROP BRANCH) as a commit of its
 * own. No-op without a file. false with err set if writing failed. */
bool store_write_branches(Db *db, DbError *err);
/* After DROP BRANCH: frees the pages and snapshots no branch reaches any
 * more (pages shared by several branches are never freed eagerly). */
void store_sweep(Db *db);

#endif
