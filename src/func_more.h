/* More scalar functions (SQLite core and math functions; SPEC stage 13):
 * printf/format (func_printf.c), math (sqrt, pow, exp, ln, log, log10,
 * log2, floor, ceil, trunc, mod, pi, degrees, radians, trigonometric and
 * hyperbolic), char, unicode, concat, concat_ws, sign, octet_length,
 * unhex, zeroblob, randomblob, random, likely/unlikely/likelihood.
 *
 * Ownership: results live in the statement arena (ctx->arena). */
#ifndef MINIDB_FUNC_MORE_H
#define MINIDB_FUNC_MORE_H

#include "functions.h"

extern const FuncDef more_functions[];
extern const size_t n_more_functions;
/* func_date.c: date, time, datetime, julianday, unixepoch, strftime, timediff */
extern const FuncDef date_functions[];
extern const size_t n_date_functions;
/* "non-deterministic use of date() in …" (call->pure); false. */
bool clock_error(const Expr *call, DbError *err);
/* 'now' is read again from the next statement on (db_execute). */
void datetime_statement_start(void);

bool fn_printf(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out);

#endif
