/* The first rows in an order, with a query of its own for each in the result:
 *
 *   SELECT o.id, (SELECT count(*) FROM items i WHERE i.order_id = o.id)
 *   FROM orders o ORDER BY o.placed_at DESC LIMIT 20
 *
 * In memory the results are worked out when the rows are sorted. The rows of a
 * table that is still in the file pass by once, and each of them that is among
 * the first so far, which may be every one, would have to have its results
 * then. So the query is first asked for the rowids alone.
 *
 * And of a join, or of groups that are each of one row of its table:
 *
 *   SELECT o.id, u.name, count(i.line) FROM orders o JOIN users u ON u.id =
 *   o.user_id LEFT JOIN items i ON i.order_id = o.id GROUP BY o.id
 *   ORDER BY o.placed_at DESC LIMIT 20
 *
 * where no index has the order (lead.c reads that): a pass over orders alone
 * tells its first rows, those with equal values all or none, and the join is
 * made for these. If too few come through it, once more with eight times as
 * many, and in the end for all. */
#ifndef MINIDB_LATEROWS_H
#define MINIDB_LATEROWS_H

#include "select_int.h"

/* The rows of s, bound (r), to sink, if it is such a query; *done: it was, and
 * the return value is that of ready_rows. */
bool late_rows(Select *s, ReadySelect *r, EvalCtx *ctx, int64_t limit, int64_t offset, RowSink *sink, bool *done);

#endif
