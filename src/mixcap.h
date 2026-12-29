/* The first rows by a distance and other things:
 *
 *   … ORDER BY vec_distance_cosine(c.v, ?) - d.created * 1e-10 LIMIT 10
 *   … ORDER BY vec_distance_cosine(c.v, ?) * CASE d.lang WHEN 'en' THEN 0.9 ELSE 1 END LIMIT 10
 *
 * No index has that order. But the other things are numbers between two that
 * their tables tell, so such a score is at least a + b * distance, for every
 * row. The nearest rows alone, which a search finds, have some good scores;
 * for a row that is to be among the first ones a + b * distance is no more
 * than the last of those: that is a bound on its distance, which goes to
 * WHERE, where a search finds the few rows within it.
 *
 * Rows whose score is NULL come first where ORDER BY does not say otherwise:
 * then there must be none, no value that is NULL and, with a LEFT JOIN, no row
 * without a partner. */
#ifndef MINIDB_MIXCAP_H
#define MINIDB_MIXCAP_H

#include "select_int.h"

/* The rows of s, bound (r), to sink, if it is such a query; *done: it was, and
 * the return value is that of ready_rows. */
bool mixed_rows(Select *s, ReadySelect *r, EvalCtx *ctx, int64_t limit, int64_t offset, RowSink *sink, bool *done);

#endif
