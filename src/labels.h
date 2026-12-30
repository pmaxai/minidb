/* WITHOUT ROWID: rows in the order of the PRIMARY KEY.
 *
 * Such a table is stored as any other, by rowid; but its rowids, which
 * nothing shows, are labels that keep the order of the key: a row that comes
 * between two others gets a number between theirs. So whatever reads rows
 * by rowid (scans, ties in an index, the file) has them in key order. When
 * there is no number left between two rows, all get new ones, wide apart. */
#ifndef MINIDB_LABELS_H
#define MINIDB_LABELS_H

#include "exec_int.h"

/* Between rows that come one after the other at an end; what a row that
 * comes between two is put behind the first at most, so that others that
 * follow it find room there. */
#define LABELS_APART ((int64_t)1 << 20)

/* Which of the new rows (those with need[i]) share their key: alone[i]: no other new row and no row
 * of the table has row i's; at[i]: the table's row (its position) that has it,
 * SIZE_MAX: none. (So nothing else need look for the PRIMARY KEY.) */
typedef struct LabelKeys {
    bool *alone;
    size_t *at;
    size_t shared; /* rows that are not alone */
} LabelKeys;

/* The labels of n new versions of rows (all columns), whose keys need not be
 * in the table yet: labels[i]; those with need[i] false are left alone
 * (need NULL: all). same: a row with the key of one that is there gets its
 * label (it takes its place). The table may get new labels itself: its rows
 * stay where they are, and the values of rows then lie in a. False: it would,
 * but it is a stand-in with some of its rows (cold_write.h). keys: filled in,
 * NULL: not wanted. */
bool labels_find(Table *t, Value **rows, const bool *need, size_t n, bool same, int64_t *labels, LabelKeys *keys, Arena *a);
/* The row with the PRIMARY KEY that row (all columns) has; NULL: none. */
Row *labels_row(Table *t, const Value *row);
/* The PRIMARY KEY of t; is column c of a WITHOUT ROWID table (no other) in it? */
const TableKey *labels_key(const Table *t);
bool labels_hold(const Table *t, int c);
/* Does k, a UNIQUE of the table's definition, have rows with equal values in
 * the PRIMARY KEY's order without its DESC? (SQLite's bug bba7b69f98.) */
bool labels_forward(const Table *t, const TableKey *k);
/* The first columns of the PRIMARY KEY of a WITHOUT ROWID table by which its
 * rows are sorted as a plain ORDER BY sorts (ascending, no collation), into
 * cols, max at most; how many (another table: 0). */
int labels_sorted(const Table *t, int *cols, int max);
int labels_compare(const Table *t, const TableKey *k, const Value *x, const Value *y);
/* Is every row behind the one before it (integrity_check)? */
bool labels_ok(const Table *t);

#endif
