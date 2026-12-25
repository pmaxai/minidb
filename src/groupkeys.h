/* The rows of a scan numbered by their GROUP BY values, from column copies. */
#ifndef MINIDB_GROUPKEYS_H
#define MINIDB_GROUPKEYS_H

#include "catalog.h"
#include "colcache.h"

/* A key: a column as its copy has it, or value % c, value / c (op OP_MOD,
 * OP_DIV; c > 0). */
typedef struct GroupKey {
    ColView v;
    int col;       /* the table's column (-1: computed; numbers alone) */
    int op;
    int64_t c;
    bool short_texts; /* no text of the column is longer than its prefix */
} GroupKey;

/* Group numbers, from 0 in the order of the groups' first rows (malloc'd,
 * group_numbers_free). */
typedef struct GroupNumbers {
    uint32_t *of;    /* per row its group */
    uint32_t *first; /* per group its first row */
    size_t n;        /* so many groups */
} GroupNumbers;

/* Of the m rows from lo on, or those ix lists from there. False: some key
 * has values that are not alike enough (numbers and texts, integers and
 * reals, blobs) to be told apart this way. */
bool group_numbers(const Table *t, const GroupKey *k, int nk, const uint32_t *ix, size_t lo, size_t m, GroupNumbers *out);
void group_numbers_free(GroupNumbers *g);

/* value % c, value / c or the value itself. */
int64_t group_key_int(const GroupKey *k, int64_t v);

#endif
