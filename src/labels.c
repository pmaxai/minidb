#include "labels.h"

#include <stdlib.h>
#include <string.h>

#include "rows.h"

/* Between rows that come one after the other at an end; what a row that
 * comes between two is put behind the first at most, so that others that
 * follow it find room there. */
#define APART ((int64_t)1 << 20)
#define LABEL_MOST ((int64_t)1 << 62)

const TableKey *labels_key(const Table *t) {
    for (size_t k = 0; k < t->keys.len; k++) {
        if (t->keys.items[k].primary) return &t->keys.items[k];
    }
    return NULL;
}

bool labels_hold(const Table *t, int c) {
    const TableKey *k = t->norowid ? labels_key(t) : NULL;
    for (int j = 0; k && j < k->n; j++) {
        if (k->cols[j] == c) return true;
    }
    return false;
}

int labels_sorted(const Table *t, int *cols, int max) {
    const TableKey *k = t->norowid ? labels_key(t) : NULL;
    int n = 0;
    while (k && n < max && n < k->n && !key_coll(t, k, n) && !(k->desc && k->desc[n])) cols[n] = k->cols[n], n++;
    return n;
}

bool labels_forward(const Table *t, const TableKey *k) {
    return t->norowid && !k->name && !k->primary && labels_key(t)->desc;
}

int labels_compare(const Table *t, const TableKey *k, const Value *x, const Value *y) {
    for (int j = 0; j < k->n; j++) {
        const int c = value_compare_coll(x[k->cols[j]], y[k->cols[j]], key_coll(t, k, j));
        if (c) return k->desc && k->desc[j] ? -c : c;
    }
    return 0;
}

bool labels_ok(const Table *t) {
    const TableKey *k = labels_key(t);
    for (size_t i = 1; k && i < t->rows.len; i++) {
        if (labels_compare(t, k, t->rows.items[i - 1]->vals, t->rows.items[i]->vals) >= 0) return false;
    }
    return true;
}

typedef struct New {
    const Table *t;
    const TableKey *k;
    Value **rows;
} New;

static int by_key(const void *a, const void *b, void *ud) {
    const New *w = ud;
    const size_t x = *(const size_t *)a, y = *(const size_t *)b;
    const int c = labels_compare(w->t, w->k, w->rows[x], w->rows[y]);
    return c ? c : (x > y) - (x < y);
}

/* The first row of t that is not before row. */
static size_t place_of(const Table *t, const TableKey *k, const Value *row, size_t lo) {
    size_t hi = t->rows.len;
    if (hi > lo && labels_compare(t, k, t->rows.items[hi - 1]->vals, row) < 0) return hi; /* (often: the end) */
    while (lo < hi) {
        const size_t mid = lo + (hi - lo) / 2;
        if (labels_compare(t, k, t->rows.items[mid]->vals, row) < 0) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

Row *labels_row(Table *t, const Value *row) {
    const TableKey *k = labels_key(t);
    if (t->unsorted) table_sort_rows(t);
    const size_t p = place_of(t, k, row, 0);
    return p < t->rows.len && labels_compare(t, k, t->rows.items[p]->vals, row) == 0 ? t->rows.items[p] : NULL;
}

/* Labels for the m rows order[0 … m) that all come before row p; false: there is no room. */
static bool between(const Table *t, size_t p, const size_t *order, size_t m, int64_t *labels) {
    const int64_t n = (int64_t)m;
    int64_t from, step = APART;
    if (p == t->rows.len) {
        from = p ? t->rows.items[p - 1]->rowid : 0;
        if (from > LABEL_MOST - APART * (n + 1)) return false;
    } else if (p == 0) {
        from = t->rows.items[0]->rowid;
        if (from < -LABEL_MOST + APART * (n + 1)) return false;
        from -= APART * (n + 1);
    } else {
        from = t->rows.items[p - 1]->rowid;
        int64_t gap;
        if (__builtin_sub_overflow(t->rows.items[p]->rowid, from, &gap)) gap = INT64_MAX; /* (only in a damaged file) */
        if (gap <= n) return false;
        if (gap / (n + 1) < step) step = gap / (n + 1);
    }
    for (int64_t i = 0; i < n; i++) labels[order[i]] = from + step * (i + 1);
    return true;
}

/* All rows get new labels, as far apart as n more leave room for. */
static void spread(Table *t, size_t n) {
    const int64_t total = (int64_t)(t->rows.len + n + 2);
    int64_t step = LABEL_MOST / total;
    if (step > APART << 12) step = APART << 12;
    int64_t label = -(step * ((int64_t)t->rows.len / 2));
    rows_writable(t);
    for (size_t r = 0; r < t->rows.len; r++, label += step) {
        Row *old = t->rows.items[r], *fresh = row_new(t, old->vals, label);
        rows_gone(t, old);
        rows_put(t, fresh);
        t->rows.items[r] = fresh;
    }
    table_reset_last_rowid(t);
    table_log_all(t);
    table_touch(t);
}

bool labels_find(Table *t, Value **rows, const bool *need, size_t n, bool same, int64_t *labels, Arena *a) {
    const TableKey *k = labels_key(t);
    if (t->unsorted) table_sort_rows(t);
    size_t *order = arena_alloc_raw(a, sizeof *order * (n + 1)), m = 0;
    for (size_t i = 0; i < n; i++) {
        if (!need || need[i]) order[m++] = i;
    }
    if (!k || !m) return true;
    New w = {t, k, rows};
    if (m > 1) sort_with(order, m, sizeof *order, by_key, &w);
    size_t *place = arena_alloc_raw(a, sizeof *place * (m + 1));
    for (size_t i = 0, lo = 0; i < m; i++) place[i] = lo = place_of(t, k, rows[order[i]], lo);
    for (int again = 0; again < 2; again++) {
        bool ok = true;
        for (size_t i = 0, j; i < m && ok; i = j) {
            const size_t p = place[i];
            j = i;
            if (same && p < t->rows.len) {
                while (j < m && place[j] == p && labels_compare(t, k, t->rows.items[p]->vals, rows[order[j]]) == 0) labels[order[j++]] = t->rows.items[p]->rowid;
            }
            if (j > i) continue;
            while (j < m && place[j] == p && !(same && p < t->rows.len && labels_compare(t, k, t->rows.items[p]->vals, rows[order[j]]) == 0)) j++;
            ok = between(t, p, order + i, j - i, labels);
        }
        if (ok) return true;
        if (t->partial) return false;
        for (size_t i = 0; i < n; i++) { /* (they may lie in the rows that go now) */
            for (int c = 0; c <= t->ncols; c++) rows[i][c] = value_copy(a, rows[i][c]);
        }
        spread(t, m);
    }
    return true;
}
