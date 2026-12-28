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
/* Whether something of that kind is in e (subqueries: not looked at). */
bool expr_has_kind(const Expr *e, ExprKind kind);
/* Whether t is nothing but comparisons of columns, AND, OR and NOT: they say
 * the same of 1 and 1.0. */
bool expr_compares(const Expr *t);

#endif
