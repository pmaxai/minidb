/* Groups of which each has a row that is the nearest:
 *
 *   SELECT doc, min(vec_distance_cosine(v, ?)) AS best, count(*) FROM chunks
 *   GROUP BY doc HAVING best < 0.5 ORDER BY best LIMIT 10
 *
 * HAVING's bounds on min(distance) (or max() of a score that falls with it)
 * are bounds on the distances of the rows, where nothing else is asked of the
 * groups: they go to WHERE, and a search finds the rows. With other aggregates
 * beside it, the query is first asked for the keys of the best groups alone,
 * which a search finds (group.c grouped_near, nearcap.c), and then for all it
 * wants of those. */
#ifndef MINIDB_GROUPBEST_H
#define MINIDB_GROUPBEST_H

#include "rowhold.h"
#include "select_int.h"

/* s, bound (r), with those terms in its WHERE; and its rows to sink if they
 * were found by the best groups' keys: *done (the return value is that of
 * ready_rows then). */
bool best_groups(Select *s, ReadySelect *r, EvalCtx *ctx, int64_t limit, int64_t offset, RowSink *sink, bool *done);

/* The rows of s, whose LIMIT is a guess (Select.no_ties): *s->rn_cut if there
 * are others, and then only rows that come before all of those. */
bool best_no_ties(Select *s, ReadySelect *r, EvalCtx *ctx, int64_t limit, RowSink *sink);

/* For both of these and subbest.c: */
/* call is the min() of a distance to a large table's rows (sl: what its columns
 * are of), or as much: it takes each group's nearest row. */
bool best_takes_nearest(EvalCtx *ctx, const SourceList *sl, const Expr *call);
/* Is one of a distance's vectors a column of a large table? */
bool distance_of_large(const SourceList *sl, const Expr *d);
/* x AND y (NULL: nothing). */
Expr *best_also(Arena *a, Expr *x, Expr *y);
/* key IN (the first values of h's first n rows). */
Expr *best_key_in(Arena *a, Expr *key, const RowHold *h, size_t n);
/* s for another run beside its own. */
Select *best_copy(Arena *a, const Select *s, Expr *where);

#endif
