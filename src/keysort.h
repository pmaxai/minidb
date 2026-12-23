/* Sorting rows by lists of values, in the order of value_compare: numbers
 * by their value, texts byte by byte; far fewer comparisons than a sort by
 * a function, as most are decided 8 bytes at a time (colindex.h
 * colidx_prefix). Used by column indexes, ORDER BY, GROUP BY and window
 * functions. */
#ifndef MINIDB_KEYSORT_H
#define MINIDB_KEYSORT_H

#include "value.h"

/* A row: its number, and the prefix of its first value. */
typedef struct KeyAt {
    uint64_t p;
    uint32_t at;
} KeyAt;

typedef struct KeySort {
    const Value *(*vals)(const void *ud, uint32_t at); /* the values of row at */
    const void *ud;
    const int *col;         /* … the key is these of them (NULL: the first n) */
    int n;
    const int *coll;        /* per key value (NULL: all BINARY) */
    const bool *desc;       /* … greatest first (NULL: none) */
    const bool *nulls_last; /* … (NULL: NULLs count as the smallest values) */
    bool ints;              /* the prefixes of the first value hold its numbers in full (small integers alone) */
} KeySort;

/* Sorts a[0..n); rows whose values are equal stay in the order they are in.
 * ready: their p are made already (of ascending BINARY values). In the end
 * p is the prefix of the first value (desc: its complement). */
void key_sort(const KeySort *k, KeyAt *a, size_t n, bool ready);
/* By p alone, whatever it is. */
void key_sort_by_p(KeyAt *a, size_t n);

#endif
