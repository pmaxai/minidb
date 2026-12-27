/* Many lookups in one column index within a statement, as a join or a
 * correlated subquery makes them: once they are a good part of as many as the
 * table has rows, and the index is on integers that lie close together, the
 * entries of each value are found by its number in an array, and those of
 * the second column's by a binary search among its values next to each other,
 * without a look at the rows. Else as colidx_find. */
#ifndef MINIDB_COLSPANS_H
#define MINIDB_COLSPANS_H

#include "colindex.h"

typedef struct ColFinder {
    size_t asked;           /* lookups so far */
    bool tried;
    struct ColSpans *spans; /* NULL: not (yet) */
} ColFinder;

/* colidx_find for index k of t, always the same with one finder ({0} to
 * start), whose arena keep holds what is made for it. */
bool colfinder_find(ColFinder *f, Table *t, const TableKey *k, const KeyProbe *q, Arena *keep, Arena *a, const uint32_t **pos, size_t *n);

#endif
