/* Questions about a statement's tree (no state, nothing allocated). */
#ifndef MINIDB_ASTWALK_H
#define MINIDB_ASTWALK_H

#include <stdbool.h>

#include "ast.h"

/* Whether a query inside e (a subquery, EXISTS, IN (SELECT …)) names table
 * `name` in a FROM clause, at any depth. */
bool expr_reads_table(const Expr *e, const char *name);
/* Whether s (its compound cores, CTEs, FROM subqueries and expressions
 * included) names table `name` in a FROM clause. */
bool select_reads_table(const Select *s, const char *name);
/* Whether e holds a subquery (scalar, EXISTS, IN (SELECT …)). */
bool expr_has_subquery(const Expr *e);

#endif
