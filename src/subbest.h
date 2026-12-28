/* The documents by their nearest chunk, asked for with a subquery per row:
 *
 *   SELECT d.title, (SELECT min(vec_distance_cosine(c.v, ?)) FROM chunks c
 *   WHERE c.doc_id = d.id) AS best FROM docs d ORDER BY best LIMIT 10
 *
 * The keys of the best groups of chunks are found by a search (groupbest.h),
 * and the query runs for the rows with these keys alone, and those without a
 * chunk, whose NULL comes first. */
#ifndef MINIDB_SUBBEST_H
#define MINIDB_SUBBEST_H

#include "select_int.h"

/* The rows of s, bound (r), to sink if it is such a query and the way pays:
 * *done, and the return value is that of ready_rows. */
bool best_by_sub(Select *s, ReadySelect *r, EvalCtx *ctx, int64_t limit, int64_t offset, RowSink *sink, bool *done);

#endif
