/* INSERT, UPDATE and DELETE on a large table that is still in the file,
 * outside a transaction, without reading it whole.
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
 * Not for statements with a subquery (it could read the table), ON
 * CONFLICT clauses and OR FAIL / OR ROLLBACK, nor in the server (its
 * tables are shared). */
#ifndef MINIDB_COLD_WRITE_H
#define MINIDB_COLD_WRITE_H

#include "exec_int.h"

/* Before the statement: puts a stand-in into the catalog if it is one for
 * this; NULL if not. */
Table *cold_write_begin(Db *db, const Stmt *st);
/* t (from the catalog; nothing is done if it is no stand-in) gets the
 * rows WHERE can keep, all rows with whole. */
bool cold_write_rows(Table *t, const SourceList *sl, Expr *where, EvalCtx *ctx, bool whole);
/* DELETE of every row: t becomes an empty table; how many there were, 0 if
 * t is no stand-in. */
uint64_t cold_delete_all(Table *t);
/* The rows that new rows (values converted, rowid in slot rowid_col or
 * NULL for the next one) could collide with. */
bool cold_insert_rows(Db *db, Table *t, Value *const *rows, size_t n, int rowid_col, DbError *err);
/* After the statement, before the commit; and after the commit (or
 * without one: ok = false). */
void cold_write_settle(Db *db, Table *t);
void cold_write_end(Db *db, Table *t, bool ok);

#endif
