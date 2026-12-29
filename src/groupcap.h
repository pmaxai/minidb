/* The nearest rows of each of a few groups:
 *
 *   SELECT d.lang, min(vec_distance_cosine(c.v, ?)) FROM chunks c JOIN docs d
 *   ON d.id = c.doc_id GROUP BY d.lang
 *
 *   SELECT … FROM (SELECT …, row_number() OVER (PARTITION BY d.tenant ORDER BY
 *   vec_distance_cosine(c.v, ?)) AS rn …) WHERE rn <= 3
 *
 * Among the nearest rows of all, some hundred, there are such of every group.
 * The distance of the last one needed is a bound for WHERE that changes nothing
 * of the result, and a search finds the rows within it. */
#ifndef MINIDB_GROUPCAP_H
#define MINIDB_GROUPCAP_H

#include "select_int.h"

typedef struct FewGroups {
    const Expr *key; /* a column */
    Expr *score;     /* that of a distance to a large table's rows, */
    bool down;       /* the greatest first */
    bool nones;      /* rows without a distance come before all others (then there is no term) */
    int64_t each;    /* so many rows of each group are wanted, */
    bool sorts;      /* without a term, a window sorts all rows: it takes longer than groups do */
    int64_t most;    /* if there are no more groups than that */
    bool few;        /* set: there are no more */
} FewGroups;

/* A term for the WHERE of s, `score <= number` (down: >=), that leaves the
 * first `each` rows of each group. NULL: there are too many groups, or some
 * have no such rows near the vector, as far as a search tells, or it would not
 * be faster. */
Expr *few_groups_cap(Select *s, const SourceList *sl, EvalCtx *ctx, FewGroups *g);

/* Has key, a column of a table of s, no more than `most` values (and few), as
 * a sample tells? */
bool few_groups_there(const Select *s, const SourceList *sl, EvalCtx *ctx, const Expr *key, int64_t most);

/* The same for the first rows of a window's partitions: s's WHERE with it, or
 * as it is. */
const Expr *few_partitions(Select *s, const SourceList *sl, EvalCtx *ctx, const WinNeed *need);

#endif
