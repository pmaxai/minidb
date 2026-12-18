/* Executor internals shared by exec.c (statements), bind.c (names),
 * select.c (SELECT pipeline), tablefunc.c (FROM functions) and vindex.c
 * (vector indexes). Not for use outside the executor.
 *
 * Ownership: Db owns the catalog, the vector indexes (VecIndex, malloc'd,
 * freed by vindex_free_all) and the statement arena. Everything built
 * while running one statement lives in db->stmt_arena unless it is stored
 * in a table. */
#ifndef MINIDB_EXEC_INT_H
#define MINIDB_EXEC_INT_H

#include "ast.h"
#include "catalog.h"
#include "error.h"
#include "exec.h"
#include "eval.h"
#include "hashmap.h"
#include "methods.h"
#include "output.h"
#include "util.h"
#include "vector.h"

struct Db {
    char *path;       /* NULL for an in-memory database */
    Catalog catalog;
    HashMap vindexes; /* name (case-insensitive) → VecIndex* */
    Arena stmt_arena;
};

/* ---- bind.c ---- */
typedef struct BindScope {
    const Table *t;
    const ResultCol *aliases; /* result columns whose aliases may be used */
    int nalias;
} BindScope;

/* Resolves column references against t (may be NULL). */
bool bind_expr(Expr *e, const Table *t, DbError *err);
bool bind_scoped(Expr *e, const BindScope *sc, DbError *err);
/* Adds "columns of t: a, b, ..." as the error hint. */
void column_list_hint(DbError *err, const Table *t);

/* ---- select.c ---- */
bool exec_select(Db *db, Select *s, Output *out, DbError *err);

/* ---- tablefunc.c ---- */
/* Runs the table function named in s->from; returns a temporary table the
 * caller frees, or NULL with ctx->err set. */
Table *table_function(Select *s, EvalCtx *ctx);

/* ---- vindex.c ---- */
bool exec_create_vector_index(Db *db, VecIndexDef *d, Output *out, DbError *err);
bool exec_drop_index(Db *db, DropIndex *d, Output *out, DbError *err);
/* Drops the vector indexes of a table that is being dropped. */
void drop_table_indexes(Db *db, const char *table);
void vindex_free_all(Db *db);

#endif
