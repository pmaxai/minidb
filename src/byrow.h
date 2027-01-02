/* What a statement keeps while it changes its rows one after the other (on a
 * table with triggers or foreign keys, trigger_rows.c, or where OR REPLACE
 * may change a row again, dml_change.c). Each row runs a copy
 * of its expressions, bound anew, as triggers may have changed any table;
 * two things last longer than a row:
 *
 * - A subquery that does not depend on the row runs once for the statement,
 *   when its value is first needed, as in SQLite (UPDATE t SET a = (SELECT
 *   max(a) + 1 FROM t) gives all rows the same value): Select.once.
 * - WITH in front of the statement: each row's queries read copies of its
 *   tables' queries as they were parsed.
 *
 * Ownership: the values and copies are the ByRow's own. */
#ifndef MINIDB_BYROW_H
#define MINIDB_BYROW_H

#include "arena.h"
#include "eval.h"
#include "exec_int.h"

typedef struct ByRow {
    Arena arena;
    Cte *ctes; /* NULL: none that the expressions could read */
    int nctes;
} ByRow;

/* Before anything of the statement ran. */
void by_row_begin(ByRow *b);
/* The expressions e (a copy for this statement only) are what the rows copy. */
void by_row_reads(Db *db, ByRow *b, Expr *e);
/* The WITH tables now in sight (Db.ctes, not read yet) stay for them. */
void by_row_with(Db *db, ByRow *b);
/* In a row's Nest (trigger.h): they are in sight there. */
void by_row_sees(Db *db, const ByRow *b);
void by_row_end(ByRow *b);

/* subquery.c: sub has run and depends on nothing outside: n rows of w values. */
void once_keep(struct Once *o, const Value *vals, size_t n, size_t w);

#endif
