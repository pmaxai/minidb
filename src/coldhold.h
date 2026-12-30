/* A correlated subquery on a table that is still in the file:
 *
 *   SELECT o.id, (SELECT sum(i.qty) FROM items i WHERE i.order_id = o.id)
 *   FROM orders o WHERE o.placed_at > '2026-12-01'
 *
 * Run row by row, each run finds its few rows in the file anew, which takes
 * ten times as long as in memory. Where the rows of the query around are known
 * (a table in memory, or a stand-in that has its rows), the rows of `items`
 * for all their keys are read at once into one stand-in, which stays until the
 * statement ends: the subquery's table from then on (FromItem.kept), an
 * ordinary small one, so all that makes later runs fast in memory (select.c
 * run_again, sublookup.c) does so here, too.
 *
 * A row with another key than those (none is known that comes): the subquery
 * reads the file again, run by run.
 * Memory: the keys are among Db.sub_groups, the stand-in belongs to the Db
 * (cold.h); if it goes earlier than the statement (cold_release), the subquery
 * is told (cold_hold_lost). */
#ifndef MINIDB_COLDHOLD_H
#define MINIDB_COLDHOLD_H

#include "exec_int.h"

/* Before a run of sub, bound and correlated, for the current row of ctx: are
 * the rows it can find in memory? */
bool cold_held(EvalCtx *ctx, Select *sub);
/* Has the query of ctx subqueries that would gain by it, if its own rows were known? */
bool cold_hold_wanted(EvalCtx *ctx);
/* Its stand-in's rows are gone. */
void cold_hold_lost(Select *sub);

#endif
