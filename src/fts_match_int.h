/* Private to the evaluation of MATCH: fts_match.c (rows, bm25),
 * fts_text.c (highlight, snippet) and fts_topk.c (the first k rows by
 * rank). */
#ifndef MINIDB_FTS_MATCH_INT_H
#define MINIDB_FTS_MATCH_INT_H

#include "fts_match.h"

#include "fts_index.h"
#include "fts_query.h"

/* One column's tokens: token i is id[i] (term ids of the posting index's
 * forward index) or, when id is NULL, the text buf + off[i], len[i]
 * bytes (tokenized for this row). */
typedef struct ColToks {
    const char *buf;
    const size_t *off, *len;
    const uint32_t *id;
    size_t n;
} ColToks;

/* bm25(t) and rank number the query's phrases in its order. */
struct FqRef {
    const FqNode *node;
    int i; /* phrase i of node */
};

/* The query text q parsed into fc->q (again when the text changes). */
bool fts_ensure_query(EvalCtx *ctx, FtsMatchCache *fc, Value q);
/* The query's terms as ids of index ix (once per index state). */
void fts_resolve_tree(FqNode *n, const FtsIndex *ix, Arena *a);
/* Row r of the index's table from the forward index into fc->cols;
 * fc->ntok = its tokens. The query must be resolved. */
ColToks *fts_forward_row(EvalCtx *ctx, FtsMatchCache *fc, const FtsIndex *ix, size_t r);
bool fts_node_match(const FqNode *n, const ColToks *cols, const FtsTable *f, int only);
/* bm25's numbers for the whole table, once per query and table version;
 * or, when only the query's first phrase counts for the rows in question
 * (the others occur in none of them), with the rows holding that. */
bool fts_bm25_stats(EvalCtx *ctx, FtsMatchCache *fc);
void fts_first_stats(EvalCtx *ctx, FtsMatchCache *fc, const FtsIndex *ix, int64_t nhit);
/* SQLite's score of a row whose tokens are cols (fc->ntok of them), with
 * column weights w; matched: the row matches fc->q. */
double fts_bm25_row(FtsMatchCache *fc, const ColToks *cols, const double *w, bool matched);

typedef struct PosList {
    int64_t *p;
    size_t n, cap;
} PosList;

/* A row's columns tokenized into fc->cols (fc->ntok tokens in all). */
ColToks *fts_tokenize_row(EvalCtx *ctx, FtsMatchCache *fc, const Value *row);
void fts_instances(FtsMatchCache *fc, const ColToks *cols, int col, PosList *inst);
int *fts_phrase_sizes(EvalCtx *ctx, const FtsMatchCache *fc, int *nphrases);

/* fts_text.c: highlight() and snippet() for the current row (fc = NULL or
 * without a query: no MATCH, nothing is marked). */
bool fts_highlight(EvalCtx *ctx, const Expr *e, FtsMatchCache *fc, Value *out);
bool fts_snippet(EvalCtx *ctx, const Expr *e, FtsMatchCache *fc, Value *out);

#endif
