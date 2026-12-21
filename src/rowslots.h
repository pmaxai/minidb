/* Numbers for the rows of a table that stay the same when other rows are
 * deleted, for what is made from the rows and kept up to date with them
 * (the keyword index, the inverted files of vector indexes). Slots are
 * given in the order of the table's rows; where a row was deleted its slot
 * is dead. As long as none is, a row's slot is its position.
 *
 * Ownership: a RowSlots holds a reference (Row.refs) on every live row, so
 * that none of them can be freed and its address come back as another row:
 * equal pointers are the same row, which is immutable. */
#ifndef MINIDB_ROWSLOTS_H
#define MINIDB_ROWSLOTS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "arena.h"
#include "catalog.h"
#include "util.h"

typedef struct RowSlots {
    Row **row;    /* NULL: dead */
    size_t n, cap; /* slots */
    size_t live;
    VEC(uint32_t) dead; /* ascending */
} RowSlots;

/* Lets go of everything (all zero is an empty one). */
void slots_free(RowSlots *s);
/* Room for n slots. */
void slots_reserve(RowSlots *s, size_t n);
/* Slot i gets row r, or loses its row (a dead one has to be buried, too). */
static inline void slots_put(RowSlots *s, size_t i, Row *r) {
    row_ref(r);
    s->row[i] = r;
}
static inline void slots_drop(RowSlots *s, size_t i) {
    row_unref(s->row[i]);
    s->row[i] = NULL;
}
/* These n slots (ascending) are dead now. */
void slots_bury(RowSlots *s, const uint32_t *gone, size_t n);
/* Whether there are so many dead ones that packing pays. */
static inline bool slots_sparse(const RowSlots *s) { return s->dead.len > s->live / 16 + 64; }
/* Numbers the live slots anew without the dead ones; returns the new
 * number of each old one (UINT32_MAX: it was dead), to be freed. */
uint32_t *slots_pack(RowSlots *s);

/* How t's rows differ from the live slots. */
typedef struct RowDiff {
    VEC(uint32_t) gone;    /* slots, ascending */
    VEC(uint32_t) changed; /* slots whose row is another one now, … */
    VEC(uint32_t) pos;     /* … and where that is in the table */
    size_t from;           /* the table's rows from here on are new */
} RowDiff;
/* False: a row came between others, or more than most rows are gone or
 * changed. (About 0.1 ms per 100,000 rows: pointers are compared.) */
bool slots_diff(const RowSlots *s, const Table *t, size_t most, RowDiff *d);
void rowdiff_free(RowDiff *d);

/* The position of a slot's row. */
uint32_t slots_pos(const RowSlots *s, uint32_t slot);
/* The same for n slots in place, and the other way round (in a, or pos
 * itself): quick for ascending numbers. */
void slots_to_positions(const RowSlots *s, uint32_t *slots, size_t n);
const uint32_t *slots_of_positions(const RowSlots *s, const uint32_t *pos, size_t n, Arena *a);

#endif
