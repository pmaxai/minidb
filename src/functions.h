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
} FuncDef;

const FuncDef *find_function(const char *name);
/* Evaluates the arguments and calls the function. */
bool call_function(EvalCtx *ctx, const Expr *e, Value *out);

#endif
