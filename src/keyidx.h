/* A table's rows by unique key (PRIMARY KEY, UNIQUE, unique indexes): the
 * lookups INSERT, UPDATE and upserts find duplicates with. They are kept
 * on the table (Table.keyidx, owned by it), follow appended rows when next
 * used, and rows changed one at a time through the functions below; any
 * other change leaves them behind (KeyIdx.version), and the next use
 * builds them again. */
#ifndef MINIDB_KEYIDX_H
#define MINIDB_KEYIDX_H

#include "catalog.h"

/* Equal, non-NULL values of a and b in every column of k? */
bool keys_equal(const Table *t, const Value *a, const Value *b, const TableKey *k);
/* A hash of key's value in vals, in the key's collations (equal keys, equal
 * hashes); false if a part of it is NULL. int_hash: of a rowid. */
bool key_hash(const Table *t, const TableKey *key, const Value *vals, uint64_t *h);
uint64_t int_hash(int64_t i);

/* The row of t whose key equals vals' (NULL: none, or vals has a NULL in
 * it); *used = false: no lookup (a small table, or one that changes more
 * than it is searched) and the caller scans. many: more searches follow. */
Row *key_find(Table *t, const TableKey *key, const Value *vals, bool many, bool *used);
/* The same with key_hash's h of vals (which has no NULL in the key). */
Row *key_find_hash(Table *t, const TableKey *key, const Value *vals, uint64_t h, bool many, bool *used);
/* The same without making or counting anything, so for several threads at
 * once: *used = false if the lookup is not there, or not up to date. */
Row *key_find_still(const Table *t, const TableKey *key, const Value *vals, bool *used);
/* The place of a key with this hash (row: the row there) is on its way from
 * memory, if the lookup is there. */
void key_fetch(const Table *t, const TableKey *key, uint64_t h, bool row);
void keyidx_free(KeyIdx *ki);

/* A column that was not declared UNIQUE as a key: *k (its column *col, which
 * has to stay), and whether its values, but NULLs, are all different now.
 * The answer is kept until the table changes; key_find_still finds the rows
 * by it unless the table is small. */
void key_of_column(TableKey *k, int *col);
bool key_found(Table *t, int col);
/* The position of the row with this rowid, -1 = none: for tables in rowid
 * order (not Table.unsorted). */
long rowid_position(const Table *t, int64_t rowid);
/* How many of the rows t (by ascending rowids) have smaller ones. */
size_t rowids_below(const Table *t, int64_t rowid);
/* The position of row in t, -1 = not there. */
long row_position(const Table *t, const Row *row);

/* Rows old[j] at positions pos[j] are about to become fresh[j] (NULL: it
 * stays), in place: _out while the old ones are still there, _in after the
 * table was touched. v: its version before the change. */
void keys_out(Table *t, uint64_t v, const size_t *pos, Row *const *old, Row *const *fresh, size_t m);
void keys_in(Table *t, uint64_t v, const size_t *pos, Row *const *fresh, size_t m);
/* Rows old[j] at positions pos[j] leave the table (called while they are
 * there); then, after the touch, keys_carry. */
void keys_deleted(Table *t, uint64_t v, const size_t *pos, Row *const *old, size_t m);

/* Before rows only change places: lookups that lack a few of the last rows
 * get them (others are left behind). */
void keys_settle(Table *t);
/* After the rows moved (keys_settle) or left (keys_deleted), and the touch:
 * the lookups right at version v are right now, too. */
void keys_carry(Table *t, uint64_t v);

/* ROLLBACK: `to` is the table again that `from` was made a copy of and took
 * the lookups from (txn.c table_for_write); it gets them back without
 * from's changes, if those are few. */
void keys_return(Table *to, Table *from);

#endif
