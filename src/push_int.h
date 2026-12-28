/* push.c, pushlimit.c: a query and one item of its FROM. */
#ifndef MINIDB_PUSH_INT_H
#define MINIDB_PUSH_INT_H

#include "exec_int.h"
#include "itemcols.h"

typedef struct Push {
    Db *db;
    Arena *a;
    const EvalCtx *out; /* the query around … */
    Select *by;         /* the query that reads … */
    const FromItem *it; /* … this item: */
    Select *sub;
    const char *const *names; /* its columns' names, where a view or WITH table lists them */
    int nnames;
    bool top;           /* … no other query is around that */
    size_t sees;        /* the WITH tables it sees */
    ItemCols shown;     /* … its own names for them */
    const Select *head; /* a core of a compound: the first one, whose names count (NULL: no compound) */
    bool sets;          /* … with UNION, INTERSECT or EXCEPT, which keep one of the rows that are equal */
    bool filled;        /* the conditions now told stand behind an outer join that gives the item rows of NULLs */
    bool all;           /* … every condition has gone in, on a stored column that all cores keep alike */
    bool strict;        /* … only on columns that compare alike in all cores (Select.strict) */
    bool sure;          /* … every condition has gone in, and is a comparison with a number */
} Push;

/* Is there a column of that name in item k of q? 1, 0, or -1: not known. */
int push_item_has(const Push *p, const Select *q, int k, const char *name);
/* The place among the subquery's columns (the first core's, of a compound) of
 * the one called name, or -1; its expression (or NULL). */
int push_place_of(const Push *p, const char *name);
const Expr *push_result_column(const Push *p, const char *name);
/* Does the column that e names have the same affinity and collation in every
 * core, *stored: as a stored one? */
bool push_kept_alike(const Push *p, const Expr *e, bool *stored);
/* The collation of x, a result of core c. */
int push_result_coll(const Push *p, const Select *c, int at);

/* The query does nothing but show the first rows (ordered: in an order of
 * its own, which the compound is told, too). */
void push_limit(Push *p, bool ordered);
/* … the first rows by a column of a subquery that keeps the first row of each
 * partition (Select.rn_lead). */
void push_lead(Push *p);

#endif
