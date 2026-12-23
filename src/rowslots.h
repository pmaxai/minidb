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
    uint32_t *first;    /* how many of them are before slot 256 * b, for b < nfirst (all are for others) */
    size_t nfirst;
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
/* s: t's rows as of its version v. By the table's notes of what changed
 * since (rownotes.h) if it has them, else by comparing all pointers (0.1 ms
 * per 100,000 rows). False: a row came between others, or more than most
 * rows are gone or changed. */
bool slots_diff(const RowSlots *s, const Table *t, uint64_t v, size_t most, RowDiff *d);
/* The same by the notes only; false when they do not tell. (Of s only
 * row, n, live and dead are read, and rows may be NULL where they are not
 * known.) */
bool slots_diff_noted(const RowSlots *s, const Table *t, uint64_t v, RowDiff *d);
void rowdiff_free(RowDiff *d);

/* The position of a slot's row (a few steps). */
static inline uint32_t slots_pos(const RowSlots *s, uint32_t slot) {
    const size_t n = s->dead.len, b = slot >> 8;
    size_t j = b < s->nfirst ? s->first[b] : n;
    while (j < n && s->dead.items[j] < slot) j++;
    return slot - (uint32_t)j;
}
/* The same for n slots in place, and the other way round (in a, or pos
 * itself). */
void slots_to_positions(const RowSlots *s, uint32_t *slots, size_t n);
const uint32_t *slots_of_positions(const RowSlots *s, const uint32_t *pos, size_t n, Arena *a);
void slots_from_positions(const RowSlots *s, const uint32_t *pos, size_t n, uint32_t *out);
/* The slot of the row at position pos. */
uint32_t slots_dead_to(const RowSlots *s, uint32_t pos);
static inline uint32_t slots_at(const RowSlots *s, uint32_t pos) { return s->dead.len ? pos + slots_dead_to(s, pos) : pos; }

#endif
