/* Expression evaluation: one Expr → one Value, following SQLite's rules
 * for NULL, numeric conversion, integer overflow and comparison.
 *
 * Ownership: results that need new bytes (text from ||, casts, ...) are
 * allocated in ctx->arena, the statement arena. */
#ifndef MINIDB_EVAL_H
#define MINIDB_EVAL_H

#include "arena.h"
#include "ast.h"
#include "error.h"
#include "value.h"

typedef struct EvalCtx {
    Arena *arena;
    DbError *err;
    const Value *row;      /* current row for EX_COLUMN (bound by exec) */
    int64_t rowid;
    const Value *agg_vals; /* finished aggregates of the current group */
} EvalCtx;

/* Returns false and sets ctx->err on error. */
bool eval_expr(EvalCtx *ctx, const Expr *e, Value *out);

/* Binary/unary operators on values (shared with the executor). */
Value op_binary(EvalCtx *ctx, OpKind op, Value a, Value b);
Value op_unary(OpKind op, Value a);

#endif
