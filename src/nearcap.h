/* A few vectors against all of another table:
 *
 *   SELECT b.doc, min(vec_distance_cosine(a.v, b.v)) AS d FROM chunks a JOIN
 *   chunks b ON b.doc <> a.doc WHERE a.doc = 5 GROUP BY b.doc ORDER BY d
 *   LIMIT 10                                             (related documents)
 *
 * How near the tenth will be is guessed from what a search for each of the few
 * finds: the query runs with d < that in its WHERE, for the rows that these
 * searches found, which are all below it (of many vectors only some are asked,
 * and the rows come from a search for the distance each: vecnear.c), and if
 * that leaves fewer rows than the LIMIT, again with a larger distance, and in
 * the end without. */
#ifndef MINIDB_NEARCAP_H
#define MINIDB_NEARCAP_H

#include "select_int.h"

/* The rows of s, bound (r), to sink, if it is such a query; *done: it was, and
 * the return value is that of ready_rows. */
bool near_capped_rows(Select *s, ReadySelect *r, EvalCtx *ctx, int64_t limit, int64_t offset, RowSink *sink, bool *done);
/* The share of the rows of src (in memory; else 1) that own, on that table
 * alone, lets through, by a look at some. */
double share_kept(const EvalCtx *outside, const Source *src, const Expr *own);
/* The nearest rows of a table in the file for each of a few of another, for
 * the first rows of a window's partitions: s's WHERE, and that the table's
 * rows are among those that such a search each finds; just WHERE: it is no
 * such query, or they were not found so. */
const Expr *near_partners(Select *s, const SourceList *sl, EvalCtx *ctx, const WinNeed *need);

#endif
