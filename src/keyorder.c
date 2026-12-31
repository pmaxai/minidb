/* The rows of a table in the order of one of its indexes, collations, DESC
 * and all: small tables are read as SQLite's index has them (covering.c,
 * access.c). An order of all rows is kept with the table's other caches
 * (CacheSet.orders, guarded by its build lock) for the version of the table
 * that it was made from; whoever asks gets a copy. */
#include "cacheset.h"
#include "colindex.h"
#include "exec_int.h"
#include "keysort.h"
#include "labels.h"

#include <stdlib.h>
#include <string.h>

/* For the qsort below (one statement at a time). */
static _Thread_local const Table *cw_table;
static _Thread_local const TableKey *cw_key;

static int by_columns(const Row *x, const Row *y, const TableKey *k, const bool *desc) {
    for (int j = 0; j < k->n; j++) {
        int col = k->cols[j];
        Value u = col == cw_table->ipk ? v_int(x->rowid) : x->vals[col];
        Value v = col == cw_table->ipk ? v_int(y->rowid) : y->vals[col];
        int c = value_compare_coll(u, v, key_coll(cw_table, k, j));
        if (c) return desc && desc[j] ? -c : c;
    }
    return 0;
}

static int cw_cmp(const void *a, const void *b) {
    const Row *x = cw_table->rows.items[*(const uint32_t *)a], *y = cw_table->rows.items[*(const uint32_t *)b];
    int c = by_columns(x, y, cw_key, cw_key->desc);
    if (!c && labels_forward(cw_table, cw_key)) c = by_columns(x, y, labels_key(cw_table), NULL);
    if (c) return c;
    return (x->rowid > y->rowid) - (x->rowid < y->rowid);
}

static const Value *row_vals(const void *ud, uint32_t at) { return ((Row *const *)ud)[at]->vals; }

/* Row by row by their first 8 bytes (keysort.h), if what is equal in the key
 * is to come by rowid and the table's rows do. */
static bool sorted_fast(const Table *t, const TableKey *k, uint32_t *pos, size_t n) {
    enum { WIDE = 16 };
    if (k->n > WIDE || labels_forward(t, k) || !colidx_rowid_ordered((Table *)t)) return false;
    int coll[WIDE], m = 0;
    for (; m < k->n && k->cols[m] != t->ipk; m++) coll[m] = key_coll(t, k, m);
    if (m < k->n && k->desc && k->desc[m]) return false;
    u32_sort(pos, n);
    if (!m) return true;
    KeyAt *a = xmalloc(sizeof *a * (n + 1));
    for (size_t i = 0; i < n; i++) a[i].at = pos[i];
    key_sort(&(KeySort){.vals = row_vals, .ud = t->rows.items, .col = k->cols, .n = m, .coll = coll, .desc = k->desc}, a, n, false);
    for (size_t i = 0; i < n; i++) pos[i] = a[i].at;
    free(a);
    return true;
}

/* An index on expressions: the rows of its value table stand for the table's. */
static void to_values(const Table **t, const TableKey **k) {
    if (!(*k)->values) return;
    *t = (*k)->values;
    *k = (*k)->over;
}

void rows_by_key(const Table *t, const TableKey *k, uint32_t *pos, size_t n) {
    to_values(&t, &k);
    if (n > 16 && sorted_fast(t, k, pos, n)) return;
    cw_table = t;
    cw_key = k;
    qsort(pos, n, sizeof *pos, cw_cmp);
}

bool rows_in_key_order(const Table *t, const TableKey *k, const uint32_t *pos, size_t n) {
    to_values(&t, &k);
    cw_table = t;
    cw_key = k;
    for (size_t i = 1; i < n; i++) {
        if (cw_cmp(&pos[i - 1], &pos[i]) > 0) return false;
    }
    return true;
}

/* ---- orders of all rows ---- */

typedef struct KeyOrders {
    struct KeyOrders *next;
    uint64_t birth, version; /* of the table it was made from */
    size_t rows;
    uint32_t *pos;
    int n;
    int col[]; /* per key column: itself, its collation, is it DESC */
} KeyOrders;

static bool same_key(const KeyOrders *o, const Table *t, const TableKey *k) {
    if (o->n != k->n) return false;
    for (int i = 0; i < k->n; i++) {
        if (o->col[3 * i] != k->cols[i] || o->col[3 * i + 1] != key_coll(t, k, i) || o->col[3 * i + 2] != (k->desc && k->desc[i])) return false;
    }
    return true;
}

static void all_rows_by_key(const Table *t, const TableKey *k, uint32_t *pos) {
    const size_t n = t->rows.len;
    for (size_t i = 0; i < n; i++) pos[i] = (uint32_t)i;
    rows_by_key(t, k, pos, n);
}

const uint32_t *key_order(Arena *a, const Table *t, const TableKey *k) {
    enum { FEW = 64, MANY = 8192, KEPT = 8 };
    to_values(&t, &k);
    const size_t n = t->rows.len;
    uint32_t *pos = arena_alloc_raw(a, sizeof *pos * (n + 1));
    CacheSet *cs = n >= FEW && n <= MANY && !t->origin ? cache_of(t) : NULL;
    if (!cs || !cache_build_trylock(cs)) {
        all_rows_by_key(t, k, pos);
        return pos;
    }
    KeyOrders **at = &cs->orders, *o;
    int kept = 0;
    for (; (o = *at) != NULL && !same_key(o, t, k); at = &o->next) {
        if (++kept == KEPT) break;
    }
    if (o && o->birth == t->birth && o->version == t->version && o->rows == n && same_key(o, t, k)) {
        memcpy(pos, o->pos, sizeof *pos * n);
        cache_build_unlock(cs);
        return pos;
    }
    all_rows_by_key(t, k, pos);
    if (o) { /* (an older one, or one too many) */
        *at = o->next;
        free(o->pos);
        free(o);
    }
    o = xmalloc(sizeof *o + sizeof(int) * 3 * (size_t)k->n);
    *o = (KeyOrders){.next = cs->orders, .birth = t->birth, .version = t->version, .rows = n, .n = k->n, .pos = xmalloc(sizeof *pos * n)};
    for (int i = 0; i < k->n; i++) {
        o->col[3 * i] = k->cols[i];
        o->col[3 * i + 1] = key_coll(t, k, i);
        o->col[3 * i + 2] = k->desc && k->desc[i];
    }
    memcpy(o->pos, pos, sizeof *pos * n);
    cs->orders = o;
    cache_build_unlock(cs);
    return pos;
}

void key_orders_free(struct KeyOrders *o) {
    while (o) {
        KeyOrders *next = o->next;
        free(o->pos);
        free(o);
        o = next;
    }
}
