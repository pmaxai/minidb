/* Stand-ins for writes that a transaction keeps (cold_write.h). Between its
 * statements such a table is cold as before (Table.part), but holds the rows
 * that were changed, inserted or looked at so far; its log names what
 * changed or went. A later write on it at the same level of savepoints adds
 * the rows it needs from the file, but for those the log names; whatever
 * else reads it gets all others first (store_ready). After COMMIT it is a
 * cold table again, at its new place in the file. */
#include "btree.h"
#include "catrec.h"
#include "codec.h"
#include "cold_int.h"
#include "cold_write.h"
#include "labels.h"
#include "rows.h"
#include "store.h"

#include <stdlib.h>
#include <string.h>

/* The rowids that t's changes name, ascending, each once. */
static int64_t *logged(const Table *t, int *n) {
    int64_t *ids = xmalloc(sizeof *ids * (t->log.len + 1));
    if (t->log.len) memcpy(ids, t->log.items, sizeof *ids * t->log.len);
    *n = cold_unique_ids(ids, t->log.len);
    return ids;
}

static bool among(const int64_t *ids, int n, int64_t id) {
    int lo = 0, hi = n;
    while (lo < hi) {
        const int mid = lo + (hi - lo) / 2;
        if (ids[mid] < id) lo = mid + 1;
        else hi = mid;
    }
    return lo < n && ids[lo] == id;
}

typedef struct LastRows {
    const int64_t *ids; /* the rows that changed, */
    int n;
    int64_t at[64];     /* … and those of a slice that did not */
    size_t m;
} LastRows;

static bool last_row(void *ud, int64_t rowid, const uint8_t *data, uint32_t len) {
    (void)data, (void)len;
    LastRows *l = ud;
    if (!among(l->ids, l->n, rowid)) l->at[l->m++] = rowid; /* (rows come in ascending order) */
    return true;
}

size_t cold_last_rows(Db *db, const Table *t, int64_t *out, size_t want) {
    const size_t block = sizeof((LastRows *)0)->at / sizeof(int64_t);
    LastRows l;
    int64_t *ids = logged(t, &l.n);
    l.ids = ids;
    size_t got = 0;
    for (uint64_t end = t->root_rows; end && got < want;) {
        const uint64_t n = end < block ? end : block;
        l.m = 0;
        if (!bt_slice(db->pager, t->root, end - n, n, last_row, &l)) break;
        while (l.m && got < want) out[got++] = l.at[--l.m];
        end -= n;
    }
    free(ids);
    return got;
}

/* A row of the file against a new one, by the PRIMARY KEY. */
typedef struct KeyAt {
    const Table *t;
    const TableKey *k;
    const Value *row; /* (NULL: only its rowid is asked for) */
    int upto;         /* the key's columns are all below this one */
    Arena a;
    Value *vals;
    int cmp;
    int64_t rowid;
} KeyAt;

static bool key_at(void *ud, int64_t rowid, const uint8_t *data, uint32_t len) {
    KeyAt *k = ud;
    k->rowid = rowid;
    if (!k->row) return true;
    arena_reset(&k->a);
    Dec d = {data, data + len, true};
    for (int c = 0; c < k->upto; c++) k->vals[c] = stored_value(&d, &k->a, &k->t->cols[c]);
    k->cmp = labels_compare(k->t, k->k, k->vals, k->row);
    return d.ok;
}

size_t cold_neighbours(Db *db, const Table *t, Value *const *rows, size_t n, int64_t *out) {
    const uint64_t all = t->root_rows;
    uint64_t steps = 3;
    while (all >> steps) steps++;
    if (!cold_charge(t->origin, n * steps * cold_descent(db, t->origin))) return SIZE_MAX;
    KeyAt k = {.t = t, .k = labels_key(t)};
    for (int j = 0; j < k.k->n; j++) {
        if (k.k->cols[j] >= k.upto) k.upto = k.k->cols[j] + 1;
    }
    arena_init(&k.a, 1024);
    k.vals = xcalloc((size_t)t->ncols + 1, sizeof *k.vals);
    int nl;
    int64_t *gone = logged(t, &nl);
    size_t m = 0;
    bool ok = true;
    for (size_t r = 0; r < n && ok; r++) {
        uint64_t lo = 0, hi = all;
        k.row = rows[r];
        while (lo < hi && ok) {
            const uint64_t mid = lo + (hi - lo) / 2;
            ok = bt_slice(db->pager, t->root, mid, 1, key_at, &k);
            if (k.cmp < 0) lo = mid + 1;
            else hi = mid;
        }
        k.row = NULL;
        bool left = false;
        for (uint64_t p = lo; p && ok && !left; p--) {
            ok = bt_slice(db->pager, t->root, p - 1, 1, key_at, &k);
            left = !among(gone, nl, k.rowid);
            if (ok && left) out[m++] = k.rowid;
        }
        left = false;
        for (uint64_t p = lo; p < all && ok && !left; p++) {
            ok = bt_slice(db->pager, t->root, p, 1, key_at, &k);
            left = !among(gone, nl, k.rowid);
            if (ok && left) out[m++] = k.rowid;
        }
    }
    free(gone);
    free(k.vals);
    arena_free(&k.a);
    return ok ? m : SIZE_MAX;
}

void cold_write_settle(Db *db, Table *t) {
    if (!t->partial || !t->last_unsure) return;
    /* the largest rowid left: of the rows here, or the last one in the
     * file that no change named */
    int64_t last = 0;
    const bool found = cold_last_rows(db, t, &last, 1) == 1;
    if (t->rows.len) {
        const int64_t m = t->rows.items[t->rows.len - 1]->rowid;
        if (!found || m > last) last = m;
    }
    t->last_rowid = last;
    t->last_unsure = false;
}

Table *cold_part_copy(Db *db, Table *t) {
    Table *c = table_clone(t); /* (cold as t is) */
    c->partial = c->part = true;
    c->part_work = t->part_work;
    c->last_unsure = t->last_unsure;
    c->txn_level = txn_level(db);
    catalog_put(&db->catalog, c);
    return c;
}

typedef struct Adding {
    Fill f;
    const int64_t *ids; /* the changed rows, */
    int n;
    size_t had;         /* … and the first ones of the table, which were here before */
} Adding;

static bool add_row(void *ud, int64_t rowid, const uint8_t *data, uint32_t len) {
    Adding *a = ud;
    const Table *t = a->f.to;
    size_t lo = 0, hi = a->had;
    while (lo < hi) {
        const size_t mid = lo + (hi - lo) / 2;
        if (t->rows.items[mid]->rowid < rowid) lo = mid + 1;
        else hi = mid;
    }
    if ((lo < a->had && t->rows.items[lo]->rowid == rowid) || among(a->ids, a->n, rowid)) return true;
    return cold_fill_row(&a->f, rowid, data, len);
}

/* The rows from position had on (ascending) go into their places. */
static void into_place(Table *t, size_t had) {
    const size_t n = t->rows.len - had;
    if (!n || !had || t->rows.items[had]->rowid > t->rows.items[had - 1]->rowid) return;
    rows_writable(t);
    Row **rows = t->rows.items, **new = xmalloc(sizeof *new * n);
    memcpy(new, rows + had, sizeof *new * n);
    size_t i = had, j = n;
    while (j) {
        if (i && rows[i - 1]->rowid > new[j - 1]->rowid) rows[i + j - 1] = rows[i - 1], i--;
        else rows[i + j - 1] = new[j - 1], j--;
    }
    free(new);
}

bool cold_write_more(Db *db, Table *t, const Need *need) {
    Adding a = {.had = t->rows.len};
    int64_t *ids = logged(t, &a.n);
    a.ids = ids;
    cold_fill_begin(&a.f, t);
    bool ok = true;
    if (need->ids) {
        ok = bt_get_each(db->pager, t->root, need->ids, (size_t)need->nids, add_row, &a);
    } else {
        ok = bt_slice(db->pager, t->root, need->from, need->n, add_row, &a);
    }
    cold_fill_end(&a.f);
    free(ids);
    into_place(t, a.had);
    t->cold_work = 1; /* (filled) */
    table_touch(t);
    return ok;
}

bool cold_part_rows(Db *db, const Table *t, Table *to, const Need *need) {
    int n;
    int64_t *ids = logged(t, &n);
    Adding a = {.ids = ids, .n = n};
    cold_fill_begin(&a.f, to);
    bool ok = true;
    if (need->ids) {
        ok = bt_get_each(db->pager, t->root, need->ids, (size_t)need->nids, add_row, &a);
    } else {
        ok = bt_slice(db->pager, t->root, need->from, need->n, add_row, &a);
    }
    cold_fill_end(&a.f);
    const size_t had = to->rows.len;
    for (size_t i = 0; i < t->rows.len; i++) {
        Row *r = t->rows.items[i];
        if (!among(ids, n, r->rowid)) continue;
        row_ref(r);
        rows_push(to, r);
    }
    free(ids);
    into_place(to, had);
    to->cold_work = 1;
    to->last_rowid = t->last_rowid;
    table_touch(to);
    return ok;
}

bool cold_write_complete(Db *db, Table *t) {
    Table *file = table_shell(t);
    file->log.len = 0;
    if (!store_ready(db, file)) {
        table_free(file);
        return false;
    }
    int n;
    int64_t *ids = logged(t, &n);
    const size_t nf = file->rows.len, nt = t->rows.len;
    Row **all = xmalloc(sizeof *all * (nf + nt + 1));
    size_t m = 0, j = 0;
    int k = 0;
    for (size_t i = 0; i <= nf; i++) { /* t's changed rows go before file row i */
        for (; j < nt && (i == nf || t->rows.items[j]->rowid <= file->rows.items[i]->rowid); j++) {
            if (among(ids, n, t->rows.items[j]->rowid)) all[m++] = t->rows.items[j];
        }
        if (i == nf) break;
        const int64_t id = file->rows.items[i]->rowid;
        while (k < n && ids[k] < id) k++;
        if (k == n || ids[k] != id) all[m++] = file->rows.items[i];
    }
    for (size_t i = 0; i < m; i++) row_ref(all[i]);
    rows_free(t);
    rows_reserve(t, m);
    for (size_t i = 0; i < m; i++) rows_push(t, all[i]);
    free(all);
    free(ids);
    t->mem_gen = file->mem_gen;
    t->cold = t->part = t->partial = false;
    table_free(file);
    table_touch(t);
    return true;
}

void cold_write_cool(Db *db) {
    if (!db->parts) return;
    db->parts = false;
    VEC(Table *) parts = {0};
    size_t it = 0;
    const HmEntry *e;
    while (hm_next(&db->catalog.tables, &it, &e)) {
        Table *t = e->value;
        if (t->part) vec_push(&parts, t);
    }
    for (size_t i = 0; i < parts.len; i++) {
        Table *t = parts.items[i], *cold = table_shell(t);
        cold->cold_work = t->part_work;
        catalog_put(&db->catalog, cold);
        table_free(t);
    }
    vec_free(&parts);
}

bool cold_write_complete_all(Db *db) {
    bool ok = true;
    size_t it = 0;
    const HmEntry *e;
    while (db->parts && ok && hm_next(&db->catalog.tables, &it, &e)) ok = !((Table *)e->value)->part || store_ready(db, e->value);
    return ok;
}
