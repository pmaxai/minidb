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

/* The table it searches: a stand-in bound to it may have given way to the
 * table itself (cold.h). */
static inline const Table *fts_match_table(const FtsMatchCache *fc) { return fc->t->replaced ? fc->t->origin : fc->t; }

/* The parsed query q of fc (parsed once per text and kept in fc, so the
 * scan's narrowing and the scoring share its remembered phrase rows);
 * NULL with ctx->err set if q does not parse. */
struct FqNode *fts_match_query(EvalCtx *ctx, FtsMatchCache *fc, Value q);
/* fc (NULL: none) and the MATCHes before it on the table are as they were
 * bound: the memory of what they know now goes. */
void fts_match_forget(FtsMatchCache *fc);

/* row: the table's column values; q: the query. out = 1 / 0. */
bool fts_match_row(EvalCtx *ctx, FtsMatchCache *fc, const Value *row, Value q, Value *out);

/* EX_FTS_AUX for the current row: bm25(t, weights…) or rank, SQLite's
 * scores (statistics computed once per query: one pass over the table). */
bool fts_aux_eval(EvalCtx *ctx, const Expr *e, Value *out);

/* The weights per column of e, rank or a bm25() (NULL: all 1; allocated in
 * the statement arena). False: an argument gives an error (ctx->err). */
bool fts_weights(EvalCtx *ctx, const Expr *e, const struct FtsTable *f, const double **w);

/* `… WHERE t MATCH q ORDER BY rank LIMIT k` (or bm25(t, w …), w: its
 * weights): of the candidate rows pos[0..n) (ascending positions, from
 * the posting index), the rows that match and whose rank is among the k
 * best (smallest; desc: largest), plus every row tied with the k-th, so
 * that the executor's sort over them gives the same answer as over all
 * rows. *out: ascending positions (statement arena). False with ctx->err
 * set on an error, or without it when the index is unusable. */
bool fts_match_topk(EvalCtx *ctx, FtsMatchCache *fc, Value q, const uint32_t *pos, size_t n, size_t k, bool desc,
                    bool cands_exact, const double *w, const uint32_t **out, size_t *nout);

/* Of the candidates pos (scan_narrow_match's of this very MATCH) all that
 * match, with their ranks. False: as above. */
bool fts_match_scores(EvalCtx *ctx, FtsMatchCache *fc, Value q, const uint32_t *pos, size_t n, const double *w, const uint32_t **out, const double **score,
                      size_t *nout);

/* The same for queries where one word or prefix alone makes the rank
 * (`word`, `word NOT …`) and is in many rows: finds the candidates itself.
 * False: not such a query, or no need to (then as above); no error is set. */
bool fts_rank_one_word(EvalCtx *ctx, FtsMatchCache *fc, Value q, size_t k, const uint32_t **pos, size_t *n);

#endif
