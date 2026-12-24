/* A set of rowids in an arena: nothing to free, so whoever fills it may stop
 * at any row (the matched rows of a RIGHT or FULL JOIN whose scan ends early:
 * EXISTS, LIMIT, an error). */
#ifndef MINIDB_ROWIDSET_H
#define MINIDB_ROWIDSET_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "arena.h"

/* {0}: empty. */
typedef struct RowidSet {
    int64_t *id;
    bool *used;
    size_t cap, n; /* cap: a power of two */
} RowidSet;

void rowid_add(RowidSet *s, Arena *a, int64_t id);
bool rowid_has(const RowidSet *s, int64_t id);

#endif
