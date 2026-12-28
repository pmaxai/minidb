/* A keyword search as a condition and a value of the rows of another table
 * (ftshits.c). Memory: the query's arena. */
#ifndef MINIDB_FTSHITS_H
#define MINIDB_FTSHITS_H

#include "exec_int.h"

/* bm25() for each row of base, as a column's copy has values: kind 0 where the
 * row is no hit, 2 with a double in real. */
typedef struct HitScores {
    const double *w; /* the weights per column (NULL: 1) */
    const Table *base;
    const struct HitScores *next;
    uint8_t *kind;
    int64_t *real;
} HitScores;

typedef struct Hits {
    Table *fts, *base;
    const Expr *match;
    Value q;
    const uint32_t *pos; /* rows of fts, ascending */
    size_t n;
    bool exact;          /* … each of which matches */
    EvalCtx *ctx;
    const HitScores *scores; /* those asked for so far */
} Hits;

/* The rows that the MATCH on source d of a planned join finds; NULL: other
 * conditions read d, too, or no index has them. base: the table joined to
 * it by the rowid. */
const Hits *hits_of(Scan *sc, int d, Table *base);
/* bm25() or rank (aux) of all of them. NULL: an argument is an error. */
const HitScores *hits_scores(const Hits *h, const Expr *aux);
bool hit_score(const HitScores *x, Value id, Value *out);
/* key IN (their rowids). */
Expr *hits_in(const Hits *h, Expr *key);

#endif
