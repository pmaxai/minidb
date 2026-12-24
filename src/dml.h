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
/* The one-table SourceList of a statement that writes to the table. */
bool single_source(Db *db, const char *name, char schema, uint32_t off, SourceList *sl, Source *src, DbError *err);

#endif
