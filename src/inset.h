/* Sets of values that others are tested against: x IN (…), x IN (SELECT …)
 * and EXISTS as a set (subquery.c). Testing x against every value is O(n)
 * per row; when the same values are tested a second time they go into a set:
 * a bit per number for integers close to each other, else a hash table.
 * Which side of the comparison converts depends only on the affinities, so
 * the values are converted once, and x per test.
 *
 * All of it lives in the statement arena. */
#ifndef MINIDB_INSET_H
#define MINIDB_INSET_H

#include "catalog.h"
#include "eval.h"

static inline bool is_numeric_aff(int a) { return a == AFF_NUMERIC || a == AFF_INTEGER || a == AFF_REAL; }

/* SQLite's affinity of a comparison (sqlite3CompareAffinity) of sides with
 * these (-1: none): numeric if both sides have one and either is numeric,
 * none if both have another, else the one side's. */
static inline int in_affinity(int fa, int fb) {
    if (fa != -1 && fb != -1) return is_numeric_aff(fa) || is_numeric_aff(fb) ? AFF_NUMERIC : AFF_NONE;
    return fa != -1 ? fa : fb;
}

uint64_t mix64(uint64_t h);
/* The same for equal values (1 and 1.0), compared as they are; NULL: 0. */
uint64_t value_hash(Value v);
/* Room for n bytes, the i-th of c's (two at most), where its last set had it if that is
 * enough: a list for each row of an enclosing query would fill the memory. */
void *in_set_room(EvalCtx *ctx, struct InCache *c, int i, size_t n);
void in_set_build(EvalCtx *ctx, struct InCache *c, const Expr *left, const Expr *col, const Value *vals, size_t n, int coll);
/* 1 found, 0 not (NULL if the set holds a NULL); a is not NULL. */
Value in_set_probe(EvalCtx *ctx, const struct InCache *c, const Expr *left, const Expr *col, Value a, int coll);

#endif
