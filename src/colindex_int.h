/* Shared by colindex.c (lookups, building) and colidx_follow.c (indexes
 * that follow the changes of their table's rows).
 *
 * A valid ColIndex (its version is the table's) may be behind the rows in
 * three ways, each noted when it happens:
 *  - rows appended: those from colidx_old(ci) on are in no entry,
 *  - gone: rows deleted; entries keep the numbers from before,
 *  - redo: rows in place whose key columns have other values now.
 * Lookups with few rows read the arrays past that (colindex.c "views"),
 * others have it put right first (colidx_refresh, one pass). */
#ifndef MINIDB_COLINDEX_INT_H
#define MINIDB_COLINDEX_INT_H

#include "colindex.h"
#include "keysort.h"

typedef struct {
    const Row *r;
    uint32_t pos;
    uint64_t p; /* colidx_prefix of the first key column */
} SortItem;

/* Sorts items (or compares two) into the order of index k. ints:
 * ColIndex.ints; by_pos: the rows are in rowid order. */
void colidx_sort(SortItem *items, size_t n, const TableKey *k, bool ints, bool by_pos);
/* All rows of t into that order: a (room for each) their positions with the
 * prefixes of the first column. */
void colidx_sort_rows(const Table *t, const TableKey *k, bool *ints, KeyAt *a);
void colidx_sort_by(const TableKey *k, bool ints, bool by_pos); /* what colidx_cmp goes by (this thread) */
int colidx_cmp(const void *a, const void *b);
/* The item of row pos of t; *ints becomes false unless its number is one
 * the prefix holds in full. */
SortItem colidx_item(const Table *t, const TableKey *k, size_t pos, bool *ints);

/* The valid index k, built now if it was wanted before at this version;
 * NULL (also for k NULL) if a scan should be used this time. view: it may
 * be behind the rows (the caller looks at the notes, too). */
ColIndex *colidx_usable(Table *t, const TableKey *k, bool view);
/* n more rows looked at because ci is behind; all of them so far. */
size_t colidx_looked_at(ColIndex *ci, size_t n);
/* The prefix kp of key decides alone which entries of ci have it in the
 * first column. */
bool colidx_key_whole(const ColIndex *ci, Value key, uint64_t kp);

/* How many of the ascending numbers a[0..n) are below p. */
size_t colidx_rank(const uint32_t *a, size_t n, uint32_t p);
static inline bool colidx_in(const uint32_t *a, size_t n, uint32_t p) {
    const size_t i = n ? colidx_rank(a, n, p) : 0;
    return i < n && a[i] == p;
}

/* The table's rows that ci knew, as they are numbered now: [0, this). */
static inline size_t colidx_old(const ColIndex *ci) { return ci->nrows - ci->ngone; }
/* Rows to look at besides the arrays. */
static inline size_t colidx_behind(const Table *t, const ColIndex *ci) {
    return t->rows.len - colidx_old(ci) + ci->nredo;
}
static inline bool colidx_current(const Table *t, const ColIndex *ci) {
    return !ci->ngone && !ci->nredo && ci->nrows == t->rows.len;
}

/* The arrays of ci are given up: at once, or when the statement ends (it
 * may be reading them). */
void colidx_data_release(ColIndex *ci);
void colidx_data_keep(ColIndex *ci);
/* The running statement's number (this thread's): ColIndex.used. */
uint64_t colidx_statement(void);

/* ci, with its arrays and nothing else set, becomes t's index k. */
void colidx_put(Table *t, const TableKey *k, ColIndex *ci);

/* Brings the arrays of `from` (valid, behind) up to date in `to`: the same
 * node, or a new one if other threads may read from. */
void colidx_refresh(const Table *t, const TableKey *k, const ColIndex *from, ColIndex *to);

#endif
