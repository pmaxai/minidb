/* The first page of a report by partitions:
 *
 *   SELECT cust, day, sum(amount) OVER (PARTITION BY cust ORDER BY day) FROM ord
 *   ORDER BY cust, day LIMIT 50
 *
 *   SELECT * FROM (SELECT …, row_number() OVER (PARTITION BY cust ORDER BY day
 *   DESC) AS rn FROM ord) WHERE rn = 1 ORDER BY cust LIMIT 50
 *
 * Every partition gives a row at least, so these come from the first fifty, and
 * the others need not be read: whole partitions less change nothing for the
 * window functions. */
#ifndef MINIDB_FIRSTPARTS_H
#define MINIDB_FIRSTPARTS_H

#include "select_int.h"

/* The WHERE of s, a query with window functions, with `key <= value` for the
 * first partitions that its LIMIT needs, or that of the query around it
 * (Select.rn_lead; *s->rn_cut then); as it is: it is no such query, or it has no
 * more partitions than that. */
const Expr *first_partitions(Select *s, const SourceList *sl, const ResultCol *rcs, const int *ref, EvalCtx *ctx, const ExprList *wins, int64_t limit, int64_t offset);

#endif
