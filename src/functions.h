/* Scalar SQL functions (typeof, abs, ...): a table of name → C function.
 * Aggregates live in the executor.
 *
 * Ownership: results are allocated in the EvalCtx arena. */
#ifndef MINIDB_FUNCTIONS_H
#define MINIDB_FUNCTIONS_H

#include "eval.h"

typedef bool (*ScalarFn)(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out);

typedef struct FuncDef {
    const char *name;
    int min_args;
    int max_args;   /* -1: any number */
    ScalarFn fn;
    bool nondet;    /* a new value per call (random): never cached as a constant */
} FuncDef;

const FuncDef *find_function(const char *name);
/* The i-th function (scalar ones, then aggregates and window functions, whose
 * fn is NULL); NULL after the last. */
const FuncDef *function_at(size_t i, bool *scalar);
/* Evaluates the arguments and calls the function. */
/* The scalar function a call names, or NULL with no_such_function /
 * wrong_argument_count set; bind runs it so errors come before any row. */
const FuncDef *check_function(const Expr *e, DbError *err);
bool call_function(EvalCtx *ctx, const Expr *e, Value *out);
/* Text v, the value of `from`, as a vector. A constant, e.g. the '[…]' of
 * vec_distance_cosine(emb, '[…]'), is parsed once per statement, not once
 * per row and once more by the search that finds the rows. (Calls are left
 * out: their cache holds their own result.) */
bool vector_of_text(EvalCtx *ctx, Expr *from, Value v, Value *out, DbError *err);

#endif
