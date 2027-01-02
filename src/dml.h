/* INSERT, UPDATE, DELETE and CREATE / DROP TABLE: what exec.c runs and
 * what the files share. Values built for rows live in the statement's
 * arena until they are stored. */
#ifndef MINIDB_DML_H
#define MINIDB_DML_H

#include "exec_int.h"

/* text: the source that c's places count in. */
bool exec_create_table(Db *db, CreateTable *c, const char *text, Output *out, DbError *err);
bool table_define(Table *t, const CreateTable *c, DbError *err);
bool exec_drop_table(Db *db, DropTable *d, Output *out, DbError *err);
bool exec_insert(Db *db, Stmt *st, Output *out, DbError *err);
bool exec_update(Db *db, Update *u, uint32_t stmt_off, Output *out, DbError *err);
bool exec_delete(Db *db, Delete *d, Output *out, DbError *err);
/* The same without a look at triggers (trigger.h). */
bool update_rows(Db *db, Update *u, uint32_t stmt_off, Output *out, DbError *err);
bool delete_rows(Db *db, Delete *d, Output *out, DbError *err);
/* Does setting these columns change what a unique key compares? */
bool sets_unique(Db *db, Table *t, const int *cols, int n);
/* DROP TABLE's DELETE FROM a table that foreign keys mean: no triggers. */
bool delete_quietly(Db *db, Delete *d, long long *changes, DbError *err);

/* INSERT INTO docs(docs [, rank]) VALUES ('optimize' …) of an fts5 table
 * (fts_command.c). */
bool is_fts_command(const Table *t, const Insert *ins);
bool fts_command(Db *db, const Table *t, const Insert *ins, Output *out, DbError *err);
/* The command 'rebuild' for the table called name. */
bool fts_rebuild(Db *db, const char *name, DbError *err);
/* 'rank': the function that the hidden column rank is. */
bool fts_set_rank(Db *db, const Table *t, Value rank, uint32_t off, DbError *err);

/* A constraint violation (what OR FAIL / OR ROLLBACK apply to; not a
 * datatype mismatch). */
bool is_constraint_error(const DbError *err);
/* Converts a value for storing in column c: affinity, and JSON text to
 * vectors (with a dimension check) for VECTOR(n) columns. Its errors are
 * found while running: they point to the start of the statement (SPEC
 * stage 9), whatever off says. */
bool convert_for_column(Arena *a, const Table *t, int col, Value v, Value *out, DbError *err, uint32_t off);
/* dml_self.c: do u's SET expressions read what u changes in t (changed: by
 * column, the last one the rowid)? Binds their subqueries (false with
 * ctx->err set on an error). */
bool set_reads_changes(EvalCtx *ctx, const Update *u, const Table *t, const bool *changed);
/* … may they read t at all (or a view or WITH table that does)? */
bool set_reads_rows(Db *db, const Update *u, const Table *t);
/* fresh stands in for the row at position r, which goes to old[r]. */
void stand_in(Table *t, Row **old, const bool *changed, size_t r, Row *fresh);
/* The rows old[order[0..n)] (NULL: none) back in t, which was at v_start
 * before the first stood in. */
void stand_back(Table *t, Row **old, const bool *changed, const size_t *order, size_t n, Arena *a, uint64_t v_start);
/* dml_plain.c: does u change the n rows of t in no way that needs a look at
 * other rows (target: the columns that it sets)? Then this does it, for the
 * rows at order[0 … n), and SET's expressions, bound, are run by ctx. */
bool update_is_plain(Db *db, const Update *u, const Table *t, const int *target, size_t n);
bool update_plain(Db *db, const Update *u, Table *t, SourceList *sl, EvalCtx *ctx, const int *target, const size_t *order, size_t n, uint32_t off, DbError *err);
/* INDEXED BY name (NULL: none given): is there such an index? */
bool index_there(Db *db, const char *name, uint32_t off, DbError *err);
/* The rows that WHERE keeps, found the way the scan finds them: sel[position],
 * and their positions in the order it met them (dml_delete.c). */
bool match_rows(EvalCtx *ctx, const SourceList *sl, Expr *where, bool in_order, bool *sel, size_t *n, size_t **order,
                const int **key, int *nkey);
/* The n positions in pos, of nrows, ascending. */
void in_table_order(Arena *a, size_t *pos, size_t n, size_t nrows);
/* The one-table SourceList of a statement that writes to the table. */
bool single_source(Db *db, const char *name, char schema, uint32_t off, SourceList *sl, Source *src, DbError *err);

#endif
