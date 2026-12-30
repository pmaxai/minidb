/* Join levels found by a range of rowids or of an indexed column whose
 * bounds come from the levels before them (access.c LP_RANGE). */
#ifndef MINIDB_JOINRANGE_H
#define MINIDB_JOINRANGE_H

#include "exec_int.h"

typedef struct RangeLevel RangeLevel;
/* From ON and WHERE; NULL: none. All memory is the statement's. */
RangeLevel *range_level_find(Scan *sc, int k, const Expr *where);
/* … by the condition w alone. */
RangeLevel *range_level_for(Scan *sc, int k, const Expr *w);
/* The bits of the terms that hold for every row it finds (Scan.by_paths). */
uint32_t range_level_bits(const Scan *sc, const RangeLevel *r);
/* Rowids with a bound on one side only: many rows a round. */
bool range_level_one_side(const RangeLevel *r);
/* … a range of rowids (its rows come in their order)? */
bool range_level_by_rowid(const RangeLevel *r);

/* The level starts anew: the positions [from, to), or a list of them
 * (valid until the next round), or not known. */
typedef struct RangeRows {
    enum { RANGE_UNKNOWN, RANGE_SPAN, RANGE_LIST } how;
    size_t from, to;
    const uint32_t *list;
    size_t n;
} RangeRows;
RangeRows range_level_rows(Scan *sc, int k, RangeLevel *r);
void range_level_note(const Scan *sc, int k, const RangeLevel *r, const char *before);

#endif
