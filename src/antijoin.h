/* The rows of a large table without a partner:
 *
 *   SELECT … FROM customers c LEFT JOIN orders o ON o.customer = c.id
 *   AND o.state = 'open' WHERE o.id IS NULL AND …
 *
 * is a query of customers alone, WHERE NOT EXISTS (such an order), which the
 * column copies test a block of rows at a time (colset.h). */
#ifndef MINIDB_ANTIJOIN_H
#define MINIDB_ANTIJOIN_H

#include "select_int.h"

typedef struct AntiJoin {
    Select *s; /* the query of the one table, bound: */
    SourceList sl;
    Source src;
    ReadySelect r;
    EvalCtx ctx;
} AntiJoin;

/* Is s, bound (r), such a query? */
bool anti_join(Select *s, const ReadySelect *r, EvalCtx *ctx, AntiJoin *x);

#endif
