/* Foreign keys (foreignkeys.html), enforced after PRAGMA foreign_keys = ON,
 * per session, as in SQLite (off at first).
 *
 * Definitions: Table.fkeys (fkey_def.c). A row with a foreign key is a
 * child, the row it refers to its parent. Each statement on a table that
 * has or is meant by a foreign key goes one of these ways (fk_plan):
 *
 *   FK_BEFORE  what is to be changed can be looked at before it is: do the
 *              new rows' parents exist (fk_rows_ok), do rows to be deleted
 *              have no children (fk_deletes_ok)?
 *   FK_AFTER   the table refers to itself, or a parent's key changes: the
 *              statement runs in a savepoint, and the keys that came or
 *              went are noted (fk_row). At its end (fk_close) each is
 *              looked at once: is there a child row with it and no parent?
 *   FK_SETS    ON DELETE or ON UPDATE has something to do, and it comes to
 *              the same when it is done for all rows at once: as FK_AFTER,
 *              then table by table (fkey_act.c).
 *   FK_BY_ROW  … it may not come to the same (triggers …): row by row
 *              (trigger.c), each followed by the actions it wants
 *              (fk_actions), which are run like triggers ("DELETE FROM
 *              child WHERE OLD.key = fk"); the rest as FK_AFTER.
 *
 * Statements of triggers and actions note their keys, too. Keys of
 * deferred foreign keys are noted until COMMIT and looked at then. Nothing
 * is counted: a key too many in the notes costs a lookup, no more.
 *
 * Ownership: the state (Db.fk) is the session's, made by the PRAGMA; keys
 * noted are malloc'd copies, rows wait by their references. */
#ifndef MINIDB_FKEY_H
#define MINIDB_FKEY_H

#include "exec_int.h"

/* PRAGMA foreign_keys [= x]; defer_foreign_keys [= x]: until the transaction ends. */
bool fk_on(const Db *db);
void fk_set(Db *db, bool on);
bool fk_deferring(const Db *db);
void fk_defer(Db *db, bool on);
void fk_free(Db *db);

typedef enum FkPlan { FK_NONE, FK_BEFORE, FK_AFTER, FK_SETS, FK_BY_ROW } FkPlan;
/* The way of an INSERT, UPDATE (u) or DELETE on t with this WHERE and
 * conflict clause. False: a foreign key of the table (named at off) cannot be
 * checked (no parent table, no such key). */
bool fk_plan(Db *db, const Table *t, StmtKind kind, const Update *u, const Expr *where, OnConflict oc, uint32_t off, FkPlan *plan, DbError *err);
/* INSERT into t, of many rows or with triggers (many): as in SQLite, the
 * foreign keys that refer to t are looked at then, and those that are
 * deferred with any: can they be checked? */
bool fk_parents_ok(Db *db, const Table *t, bool many, uint32_t off, DbError *err);
/* Enforced, and t has or is meant by a foreign key; its own rows are read
 * for that, too. */
bool fk_matters(Db *db, const Table *t);
bool fk_reads_itself(Db *db, const Table *t);

/* May st change t, a cold table, through a stand-in with some of its rows?
 * *later: one that is made in the savepoint of the statement. */
bool fk_leaves_cold(Db *db, const Table *t, const Stmt *st, bool *later);
/* The catalog has other tables now: what is kept of them is found anew. */
void fk_tables_changed(Db *db);

/* Before new rows are stored: FK_BEFORE's check (nothing to do while keys
 * are noted). changed: per column whether an UPDATE sets it (NULL: all).
 * *late: it is a deferred one that failed, which SQLite finds out when the
 * rows are stored. */
bool fk_rows_ok(Db *db, const Table *t, Value *const *rows, const int64_t *rowids, const bool *skip, size_t n, const bool *changed, bool *late, DbError *err);
/* Before the rows at these places are deleted. */
bool fk_deletes_ok(Db *db, const Table *t, const size_t *pos, size_t n, DbError *err);

/* A statement whose rows are noted, before its savepoint begins and before
 * that ends. ok false: it failed, nothing is looked at. */
void fk_open(Db *db);
bool fk_close(Db *db, bool ok, DbError *err);
bool fk_noting(const Db *db);
/* … closed, and its savepoint ended: undone if a key failed. */
bool fk_end(Db *db, bool ok, DbError *err);
/* A row of t came (old NULL), changed or went (now NULL). */
void fk_row(Db *db, const Table *t, Row *old, Row *now, const bool *changed);
/* What the rows since the last call want done to others (sets: FK_SETS). */
bool fk_actions(Db *db, bool sets, DbError *err);

/* COMMIT: may it be? After COMMIT or ROLLBACK: nothing is noted. */
bool fk_commit_ok(Db *db, DbError *err);
void fk_transaction_end(Db *db);

/* DROP TABLE: t's rows are deleted first, if others refer to them. */
bool fk_drop_rows(Db *db, const Table *t, DbError *err);

/* ---- fkey_def.c ---- */
/* CREATE TABLE, ADD COLUMN: c's foreign keys into t. */
bool fk_define(Table *t, const CreateTable *c, DbError *err);
/* The columns of parent that f means (malloc'd); NULL: they are neither its
 * PRIMARY KEY nor UNIQUE together. */
int *fk_parent_key(const Table *parent, const ForeignKey *f);
/* … as a key of parent (NULL: its rowid). */
const TableKey *fk_find_key(const Table *parent, const int *cols, int n);
bool fk_mismatch(const char *child, const ForeignKey *f, uint32_t off, DbError *err);
/* ALTER TABLE: t (or its column `from`) gets the name to. */
void fk_rename(Db *db, const Table *t, const char *from, const char *to);
/* … its column col goes: false if a foreign key of the table needs it;
 * then: the others' numbers. */
bool fk_drop_column_ok(const Table *t, int col, uint32_t off, DbError *err);
void fk_column_gone(Table *t, int col);
/* " REFERENCES parent (cols) ON DELETE …" */
void fk_sql(StrBuf *sb, const ForeignKey *f);
const char *fk_action_name(int action);

/* PRAGMA foreign_key_list(t), foreign_key_check[(t)]. */
bool fk_list_rows(Db *db, const char *table, void (*emit)(void *, const Value *), void *ud);
bool fk_check_rows(Db *db, const char *table, void (*emit)(void *, const Value *), void *ud, DbError *err);

#endif
