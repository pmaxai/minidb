/* Column indexes: lookups through CREATE INDEX and UNIQUE / PRIMARY KEY
 * columns.
 *
 * A ColIndex (catalog.h) is a table's row positions sorted by the columns
 * of one index (a TableKey), built from the rows when a lookup wants it and cached in the Table.
 * INSERTs, UPDATEs and DELETEs of not too many rows keep it valid: it
 * notes their rows (colidx_follow.c). Other changes (table_touch)
 * invalidate it; it is then rebuilt only when wanted twice without a
 * change in between. Results never depend on it: callers still apply the
 * whole WHERE to every row it yields.
 *
 * Ownership: the Table owns its ColIndex array (freed by table_free).
 * Returned positions point into the cache and stay valid until the table
 * changes. */
#ifndef MINIDB_COLINDEX_H
#define MINIDB_COLINDEX_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "catalog.h"

/* Builds the index of col now (CREATE INDEX sorts at once, as SQLite
 * does, instead of on the second lookup that wants it). */
void colidx_build_now(Table *t, int col);

/* Whether col is the first column of an index or key of t. */
bool colidx_covers(const Table *t, int col);
/* An automatic index on col for lookups that found none (Table.auto_keys:
 * never stored or listed; built the second time it is wanted). Safe while
 * other sessions read the table; with them about, a table whose columns
 * were added to since its first automatic index may get no further one. */
void colidx_auto_add(Table *t, int col);

/* What a lookup asks an index for: rows with its first neq columns equal
 * to eq[0..neq) under value_compare (NULL is equal to NULL) and the next
 * one (after the last: the rowid) between lo and hi (NULL pointers: no
 * bound; with one, rows holding NULL there are not among them; a bound
 * holding NULL matches nothing). */
typedef struct KeyProbe {
    const Value *eq;
    int neq;
    const Value *lo, *hi;
    bool lo_strict, hi_strict;
} KeyProbe;
/* The positions (into t->rows, in index order: index columns, then rowid)
 * of the rows that index k (of t) finds for q. False when it is not usable
 * now (too few rows, not built yet). When rows changed since it was built,
 * a few lookups read it as it is and look at the changed rows one by one
 * (the result is then made in a); others have it put right first. */
bool colidx_find(Table *t, const TableKey *k, const KeyProbe *q, Arena *a, const uint32_t **pos, size_t *n);
/* The index lookups on col alone use: the first key (PRIMARY KEY, UNIQUE,
 * unique index) that starts with it, else the first other index, else an
 * automatic one; NULL. */
const TableKey *colidx_key_for(const Table *t, int col);
/* Index k built now, as colidx_build_now. */
void colidx_make(Table *t, const TableKey *k);

/* The rows whose column col is equal to key, by colidx_key_for's index. */
bool colidx_equal(Table *t, int col, Value key, Arena *a, const uint32_t **pos, size_t *n);

/* Positions of the rows whose column col lies between lo and hi (bounds as
 * in colidx_find), in index order. False as for colidx_equal. */
bool colidx_range(Table *t, int col, const Value *lo, bool lo_strict, const Value *hi, bool hi_strict,
                  Arena *a, const uint32_t **pos, size_t *n);

/* Of the built index of col: how many entries from its start (back: its
 * end) hold its first `keys` values; SIZE_MAX if more than most (or it
 * has fewer values). */
size_t colidx_first_keys(const Table *t, int col, bool back, size_t keys, size_t most);

/* The columns the built index of col is sorted by (then rowid), valid
 * until the table changes; NULL if none is built. */
const int *colidx_key(const Table *t, int col, int *n);
/* … of index k. */
const int *colidx_key_of(const Table *t, const TableKey *k, int *n);

/* For EXPLAIN QUERY PLAN: the index a lookup on col uses, as SQLite names
 * it ("INDEX name", "INDEX sqlite_autoindex_t_N", "AUTOMATIC INDEX"). */
void colidx_describe(const Table *t, int col, char *buf, size_t n);
void colidx_describe_key(const Table *t, const TableKey *k, char *buf, size_t n);

/* An 8-byte prefix that keeps the order of value_compare: a < b gives
 * prefix(a) <= prefix(b), equal values equal prefixes. */
uint64_t colidx_prefix(Value v);
/* The value again, of a column of affinity aff: NULL, a text of up to 7
 * bytes (in text), or a number (colidx_value_whole; no blob). */
Value colidx_unprefix(uint64_t p, int aff, char text[8]);
/* No other value (of these: NULL, integers up to 2^50, texts and blobs up
 * to 7 bytes) has v's prefix. */
bool colidx_value_whole(Value v);
/* The declared index (or key) whose data lookups on col use, NULL if none
 * leads with it; and that data, if it is in memory and up to date. */
const TableKey *colidx_of(const Table *t, int col);
const ColIndex *colidx_built(const Table *t, const TableKey *k);
/* The built indexes of t, for its clone c (same rows): they share their
 * positions (table_clone). */
void colidx_clone(Table *c, const Table *t);
void colidx_free_all(ColIndex *first);
/* A DELETE took the rows at pos[0..n) (ascending) out of t's old_len rows;
 * the indexes valid at v_start (before it) note them and stay valid
 * (colindex_int.h). */
void colidx_deleted(Table *t, uint64_t v_start, size_t old_len, const size_t *pos, size_t n);
/* The rows at pos[0..n) (any order) were replaced in place by fresh (NULL:
 * not that one), which differ in the columns cols[c] (NULL: maybe all);
 * the indexes valid at v_start note them and stay valid. */
void colidx_changed(Table *t, uint64_t v_start, const bool *cols, const size_t *pos, Row *const *fresh, size_t n);
/* No row changed since version v0 but for appended ones: the indexes valid
 * then stay so. (These three keep the value tables, too: xvals.h.) */
void colidx_carry(Table *t, uint64_t v0);
/* Was a declared index of a large table in a file sorted since the last
 * call (by this thread)? */
bool colidx_made(void);
void colidx_note_made(void); /* it was (xvals.c) */
/* The running statement of this thread is over: nothing reads positions
 * that lookups gave it any more. */
void colidx_statement_end(void);

/* Whether t's rows are in ascending rowid order (cached per version). */
bool colidx_rowid_ordered(Table *t);

/* Positions [*from, *to) of the rows whose rowid r has lo <= r <= hi
 * (value_compare; a strict bound excludes equality; a NULL pointer is no
 * bound). False if the rows are not in rowid order. A bound holding SQL
 * NULL matches no rows. */
bool colidx_rowid_span(Table *t, const Value *lo, bool lo_strict, const Value *hi, bool hi_strict, size_t *from,
                       size_t *to);

#endif
