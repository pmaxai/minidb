/* Store: maps the in-memory catalogs to the page file (docs/STORAGE.md).
 * The pager root is the branch list tree (name, parent, catalog root per
 * branch); a branch's catalog is one record (rowid 1) of its catalog
 * B+tree; each table's rows live in their own B+tree keyed by rowid.
 * Opening loads every branch into memory; a commit rewrites the trees of
 * the current branch's tables marked dirty (Table.dirty), its catalog
 * record and the branch list.
 *
 * Ownership: the Db owns its Pager (db->pager, closed by store_close). */
#ifndef MINIDB_STORE_H
#define MINIDB_STORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "error.h"

typedef struct Db Db;
struct Table;

/* Opens db->path and loads everything. false with a message in errbuf. */
bool store_open(Db *db, char *errbuf, size_t errlen);
/* Reads the tables of the file opened by store_open (once; a no-op when
 * done or the file is empty). False with a message if it is corrupt. */
bool store_load(Db *db, char *errbuf, size_t errlen);
/* Before store_load: main's table `name` (schema only, not in the
 * catalog; the caller frees it) holding just its row with this rowid, read
 * by one B-tree descent. *out = NULL if there is no such table. False if
 * the file is corrupt. */
bool store_point(Db *db, const char *name, int64_t rowid, struct Table **out);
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
