/* The copy of a lookup's values (EX_LOOKUP, starjoin.c: another table's
 * column by a key in the row, perhaps by way of a third table) made for all
 * rows at once: the key becomes the other table's position, whose value is
 * taken from the copy of its column, or of an expression on that row
 * (computed_beside). For keys that are integers and lie close
 * enough together for an array; a row with another key is worked out alone.
 *
 * Ownership: lookup_fill_ready allocates, lookup_fill_free frees; the other
 * tables' copies are their sets' (held until the statement ends). */
#ifndef MINIDB_LOOKUPFILL_H
#define MINIDB_LOOKUPFILL_H

#include "colcache_int.h"

typedef struct LookupStep {
    int64_t first;         /* the least key */
    uint64_t range;        /* keys up to first + range - 1 may have a row */
    uint32_t *at;          /* by key - first: its position + 1, 0: none; NULL: key - first is the position */
    const ColCache *value; /* the column asked for; NULL: the key itself, if there is a row */
} LookupStep;

enum { LOOKUP_STEPS = 6 };
typedef struct LookupFill {
    int col, n; /* the key's column in the large table; steps */
    LookupStep step[LOOKUP_STEPS];
    bool keys_told; /* the texts are whole keys */
    bool else_all;  /* an expression: a row without a partner has a value, too, all of them the same */
} LookupFill;

/* Can the values of c, a computed copy of t, be had that way? No build lock
 * is held (it reads copies of other tables). */
bool lookup_fill_ready(LookupFill *f, const ColCache *c, const Table *t);
void lookup_fill_free(LookupFill *f);
/* Block b of c; own: this thread's, for rows with other keys. */
void lookup_fill_block(const LookupFill *f, ColCache *c, const Table *t, size_t b, ComputedRun *own);

#endif
