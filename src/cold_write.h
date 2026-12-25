/* INSERT, UPDATE and DELETE on a large table that is still in the file
 * without reading it whole.
 *
 * The statement runs on a stand-in in the catalog's place of the table:
 * the same definition and identity (uid, tree), and only the rows that
 * matter: those WHERE can keep, or those a new row could collide with
 * (cold_int.h). The changes it logs are applied to the table's tree by the
 * commit like those of any table (store_write.c works by rowid). Then the
 * table takes its place again, still unread. If the rows that matter are
 * not known (a unique key without a stored index, WHERE on a column
 * without one), the stand-in gets all rows and stays as the table.
 *
 * What subqueries, UPDATE … FROM and INSERT … SELECT read of the table is
 * the table as it was (cold_write_source): they are done before the first
 * row changes. Not for a SET whose subquery reads the table (SQLite shows it
 * the rows that have changed) and OR FAIL / OR ROLLBACK, nor in the server
 * (its tables are shared). An UPDATE of a unique column gets the rows that
 * its new values may meet when it knows them (cold_update_rows).
 *
 * In a transaction the stand-in stays after its statement: cold_txn.c. So
 * a statement that is several inside runs in a savepoint of its own and has
 * one stand-in after the other: what foreign keys want done (fkey_act.c),
 * each row of a table with triggers and each statement of theirs
 * (trigger_rows.c), upserts (upsert.c), commands of keyword tables. While
 * one of them is open nothing else changes its table. */
#ifndef MINIDB_COLD_WRITE_H
#define MINIDB_COLD_WRITE_H

#include "exec_int.h"

/* Before the statement: puts a stand-in into the catalog if it is one for
 * this; NULL if not. inner: a statement of a trigger. */
Table *cold_write_begin(Db *db, const Stmt *st, bool inner);
/* … in the savepoint of a statement whose foreign keys are looked at at
 * its end (Db.noted), for its table; for the table of an action of theirs,
 * or a row that a statement with triggers changes (NULL: read it). Each
 * is ended by cold_write_done before the next begins. */
Table *cold_write_noted(Db *db);
Table *cold_write_action(Db *db, const char *table);
/* Would u change the PRIMARY KEY of t, a WITHOUT ROWID table? Its rows may
 * get other places then: it is read whole. */
bool cold_write_moves(const Table *t, const Update *u);
/* Is it likely that cold_write_action says yes for n rows, one by one? */
bool cold_write_few(Db *db, const Table *t, size_t n);
/* … t gets the row with this rowid; the rows whose column col is one of the keys. */
bool cold_write_rowid(Db *db, Table *t, int64_t rowid, DbError *err);
bool cold_write_keys(Db *db, Table *t, int col, const Value *keys, size_t n, DbError *err);
/* t (from the catalog; nothing is done if it is no stand-in) gets the
 * rows WHERE can keep, all rows with whole. asked: WHERE as it was before
 * it was bound (cold_write_asked), for a scan of the file if no index
 * tells them. */
bool cold_write_rows(Table *t, const SourceList *sl, Expr *where, const Expr *asked, EvalCtx *ctx, bool whole);
const Expr *cold_write_asked(Db *db, const Table *t, const Expr *where);
/* … those with these rowids (UPDATE … FROM: the keys of the map). */
bool cold_write_ids(Db *db, Table *t, const HashMap *rowids, bool whole, DbError *err);
/* The stand-in t in FROM: the table it stands for, or a stand-in for
 * reading that; NULL: an error. */
Table *cold_write_source(Db *db, Table *t, DbError *err);
/* DELETE of every row: t becomes an empty table; how many there were, 0 if
 * t is no stand-in. */
uint64_t cold_delete_all(Table *t);
/* The rows that new rows (values converted, rowid in slot rowid_col or
 * NULL for the next one) could collide with; whole: every row (values of
 * the new ones are not known yet). */
bool cold_insert_rows(Db *db, Table *t, Value *const *rows, size_t n, int rowid_col, bool whole, DbError *err);
/* … that n rows of t could collide with once they have these new values
 * (rows; changed: which columns, the last one the rowid): what t has of the
 * file so far may not suffice. whole: some values are not known yet. */
bool cold_update_rows(Db *db, Table *t, Value *const *rows, size_t n, const bool *changed, bool whole, DbError *err);
/* cold_txn.c: … gets rows of the file as well; all of them (then t is a
 * table like any other); each kept one of the catalog does; after COMMIT
 * they are cold tables again. */
struct Need;
bool cold_write_more(Db *db, Table *t, const struct Need *need);
/* The rowids of the rows in t's file before and behind the places of new
 * rows in a WITHOUT ROWID table, but for those that t's changes name (then
 * the next ones), and of the rows with their keys: into out (2 * n);
 * SIZE_MAX: not worth it. */
size_t cold_neighbours(Db *db, const Table *t, Value *const *rows, size_t n, int64_t *out);
/* A kept one that a snapshot has: its copy at this level of savepoints, in the catalog. */
Table *cold_part_copy(Db *db, Table *t);
bool cold_write_complete(Db *db, Table *t);
bool cold_write_complete_all(Db *db);
/* A stand-in for reading t, one that is kept: need's rows of the file that
 * did not change, and all that did. */
bool cold_part_rows(Db *db, const Table *t, Table *to, const struct Need *need);
void cold_write_cool(Db *db);
/* After the statement, before the commit; and after the commit (or
 * without one: ok = false). */
void cold_write_settle(Db *db, Table *t);
/* The rowids of the last rows of t's table in the file that t's changes do
 * not name, at most want, the largest first; how many. */
size_t cold_last_rows(Db *db, const Table *t, int64_t *out, size_t want);
void cold_write_end(Db *db, Table *t, bool ok);
/* … both, within a transaction. */
void cold_write_done(Db *db, Table *t, bool ok);

#endif
