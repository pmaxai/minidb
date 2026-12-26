/* Sorting the entries of a column index (colindex_int.h). */
#include "bigmem.h"
#include "colindex_int.h"
#include "keysort.h"

#include <string.h>

/* A text or blob of up to 7 bytes is all in its prefix. */
static bool all_in(uint64_t p) { return (p >> 62) == 1 && (p & 31) < 8; }

static _Thread_local const TableKey *sort_key; /* for colidx_cmp (qsort has no context) */
static _Thread_local bool sort_ints, sort_by_pos; /* (ColIndex.ints; the rows are in rowid order) */

void colidx_sort_by(const TableKey *k, bool ints, bool by_pos) {
    sort_key = k;
    sort_ints = ints;
    sort_by_pos = by_pos;
}

/* Index order: all index columns, then rowid, as SQLite's index lookups
 * return rows. */
int colidx_cmp(const void *a, const void *b) {
    uint64_t pa = ((const SortItem *)a)->p, pb = ((const SortItem *)b)->p;
    if (pa != pb) return pa < pb ? -1 : 1;
    const Row *x = ((const SortItem *)a)->r, *y = ((const SortItem *)b)->r;
    const bool whole = all_in(pa) || (sort_ints && (pa >> 61) <= 1); /* (NULL, a number) */
    if (whole && sort_key->n == 1 && sort_by_pos) { /* (no row is read) */
        const uint32_t i = ((const SortItem *)a)->pos, k = ((const SortItem *)b)->pos;
        return (i > k) - (i < k);
    }
    for (int j = whole ? 1 : 0; j < sort_key->n; j++) {
        int c = value_compare(x->vals[sort_key->cols[j]], y->vals[sort_key->cols[j]]);
        if (c) return c;
    }
    return (x->rowid > y->rowid) - (x->rowid < y->rowid);
}

static const Value *item_vals(const void *ud, uint32_t at) { return ((const SortItem *)ud)[at].r->vals; }

void colidx_sort(SortItem *items, size_t n, const TableKey *k, bool ints, bool by_pos) {
    if (n < 2) return;
    KeyAt *a = mem_alloc(sizeof *a * n);
    for (size_t i = 0; i < n; i++) a[i] = (KeyAt){by_pos ? items[i].p : (uint64_t)items[i].r->rowid ^ (uint64_t)1 << 63, (uint32_t)i};
    if (!by_pos) key_sort_by_p(a, n);
    const KeySort by = {.vals = item_vals, .ud = items, .col = k->cols, .n = k->n, .ints = ints};
    key_sort(&by, a, n, by_pos);
    SortItem *was = mem_alloc(sizeof *was * n);
    memcpy(was, items, sizeof *was * n);
    for (size_t i = 0; i < n; i++) items[i] = was[a[i].at];
    mem_free(was);
    mem_free(a);
}

static const Value *row_vals(const void *ud, uint32_t at) { return ((const Table *)ud)->rows.items[at]->vals; }

void colidx_sort_rows(const Table *t, const TableKey *k, bool *ints, KeyAt *a) {
    enum { AHEAD = 8 };
    const size_t n = t->rows.len;
    const int col = k->cols[0];
    bool ordered = true, sorted = true; /* (by rowid; by the key: rows of a PRIMARY KEY often come so) */
    *ints = true;
    for (size_t i = 0; i < n; i++) {
        if (i + AHEAD < n) __builtin_prefetch(&t->rows.items[i + AHEAD]->vals[col]);
        const Row *r = t->rows.items[i];
        const Value v = r->vals[col];
        *ints = *ints && ((v.type != VT_INT && v.type != VT_REAL) || colidx_value_whole(v));
        a[i] = (KeyAt){colidx_prefix(v), (uint32_t)i};
        ordered = ordered && (!i || t->rows.items[i - 1]->rowid < r->rowid);
        if (!sorted || !i || a[i - 1].p < a[i].p) continue;
        sorted = a[i - 1].p == a[i].p;
        for (int j = 0, c = 0; j < k->n && !c && sorted; j++) {
            c = value_compare(t->rows.items[i - 1]->vals[k->cols[j]], r->vals[k->cols[j]]);
            sorted = c <= 0;
        }
    }
    if (ordered && sorted) return;
    if (!ordered) {
        for (size_t i = 0; i < n; i++) a[i].p = (uint64_t)t->rows.items[i]->rowid ^ (uint64_t)1 << 63;
        key_sort_by_p(a, n);
    }
    const KeySort by = {.vals = row_vals, .ud = t, .col = k->cols, .n = k->n, .ints = *ints};
    key_sort(&by, a, n, ordered);
}
