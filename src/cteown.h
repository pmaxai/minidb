/* WITH tables read at several places: a query of its own for a place that
 * wants few of the rows (cteown.c). */
#ifndef MINIDB_CTEOWN_H
#define MINIDB_CTEOWN_H

#include "exec_int.h"

/* it, of the query that ctx runs, names c: if it is worth it, it->sub is now
 * a copy of c's query that has been told what is wanted of it. Tried once. */
bool cte_own_query(EvalCtx *ctx, FromItem *it, const Cte *c);
/* it, of a subquery that ctx runs, is the only reader of c, a WITH table of the
 * subquery: if it can be, c's query is now it->sub. Where it depends on the
 * query around the subquery, it runs again as it is bound then (select.c). */
bool cte_only_reader(EvalCtx *ctx, FromItem *it, const Cte *c);

#endif
