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
/* Evaluates the arguments and calls the function. */
/* The scalar function a call names, or NULL with no_such_function /
 * wrong_argument_count set; bind runs it so errors come before any row. */
const FuncDef *check_function(const Expr *e, DbError *err);
bool call_function(EvalCtx *ctx, const Expr *e, Value *out);

#endif
