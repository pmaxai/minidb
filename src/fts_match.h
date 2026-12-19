/* Evaluation of `name MATCH 'query'` (stage 8).
 *
 * Ownership: FtsMatchCache lives in the Expr (Expr.fts_store); the parsed
 * query and its text live in the statement arena (ctx->arena). */
#ifndef MINIDB_FTS_MATCH_H
#define MINIDB_FTS_MATCH_H

#include <stdbool.h>

#include "eval.h"
#include "fts.h"

typedef struct FtsMatchCache FtsMatchCache; /* in ast.h (Expr.fts_store) */

/* row: the table's column values; q: the query. out = 1 / 0. */
bool fts_match_row(EvalCtx *ctx, FtsMatchCache *fc, const Value *row, Value q, Value *out);

/* EX_FTS_AUX for the current row: bm25(t, weights…) or rank, SQLite's
 * scores (statistics computed once per query: one pass over the table). */
bool fts_aux_eval(EvalCtx *ctx, const Expr *e, Value *out);

#endif
