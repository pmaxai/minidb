/* Reading a table's rows from its tree into memory (store.h): all of
 * them the first time, later only the leaves other processes rewrote. */
#include "store.h"

#include "bigmem.h"
#include "btree.h"
#include "catrec.h"
#include "codec.h"
#include "exec_int.h"
#include "rowmem.h"
#include "rows.h"
#include "threads.h"

#include <string.h>

/* The rows are brought up to date by walking the tree in rowid order next
 * to the rows in memory (old). While rows sit at their old positions only
 * replaced ones are noted (patch); from the first position where one was
 * added or removed in between on, the rest of the array is built anew
 * (tail). A row read again with the same content keeps its Row, so that
 * caches of rows (vcache, colcache, ivf, keyword index) only see real
 * changes. */
typedef struct Patch {
    size_t at;
    Row *row;
} Patch;

typedef struct Loader {
    Table *t;
    Arena a;       /* one row's values */
    Value *vals;
    size_t i;      /* old rows consumed */
    bool moved;    /* building tail */
    size_t base;   /* where tail starts */
    VEC(Patch) patches;
    VEC(Row *) tail;
    VEC(Row *) dropped; /* old rows no longer in the table */
    bool all_new;       /* nothing was in memory: tail holds only new rows */
    VEC(Row *) fresh;   /* else: the new rows in tail (let go of on failure) */
    RowBulk bulk;
} Loader;

static bool decode_row(Loader *l, const uint8_t *data, uint32_t len) {
    Dec d = {data, data + len, true};
    for (int c = 0; c < l->t->ncols; c++) l->vals[c] = stored_value(&d, &l->a, &l->t->cols[c]);
    return d.ok;
}

static bool same_value(Value x, Value y) {
    if (x.type != y.type) return false;
    switch (x.type) {
    case VT_NULL: return true;
    case VT_INT: return x.u.i == y.u.i;
    case VT_REAL: return memcmp(&x.u.r, &y.u.r, sizeof(double)) == 0;
    case VT_TEXT:
    case VT_BLOB: return x.n == y.n && (x.n == 0 || memcmp(x.u.s, y.u.s, x.n) == 0);
    case VT_VECTOR: return x.n == y.n && (x.n == 0 || memcmp(x.u.v, y.u.v, sizeof(float) * x.n) == 0);
    }
    return false;
}

static bool same_row(const Loader *l, const Row *r) {
    for (int c = 0; c < l->t->ncols; c++) {
        if (!same_value(r->vals[c], l->vals[c])) return false;
    }
    return true;
}

/* From here on positions differ from the old array's. */
static void start_tail(Loader *l) {
    if (l->moved) return;
    l->moved = true;
    l->base = l->i;
}

/* Old rows before position `to` are gone. */
static void drop_until(Loader *l, size_t to) {
    if (l->i >= to) return;
    start_tail(l);
    while (l->i < to) vec_push(&l->dropped, l->t->rows.items[l->i++]);
}

static bool load_row(void *ud, int64_t rowid, const uint8_t *data, uint32_t len) {
    Loader *l = ud;
    Table *t = l->t;
    size_t to = l->i;
    while (to < t->rows.len && t->rows.items[to]->rowid < rowid) to++;
    drop_until(l, to);
    if (!decode_row(l, data, len)) return false;
    bool here = l->i < t->rows.len && t->rows.items[l->i]->rowid == rowid;
    if (here && same_row(l, t->rows.items[l->i])) {
        if (l->moved) big_vec_push(&l->tail, t->rows.items[l->i]);
        l->i++;
    } else {
        Row *r = row_new_bulk(&l->bulk, t, l->vals, rowid);
        if (here) {
            vec_push(&l->dropped, t->rows.items[l->i]);
            if (l->moved) big_vec_push(&l->tail, r);
            else vec_push(&l->patches, ((Patch){l->i, r}));
            l->i++;
        } else {
            start_tail(l);
            big_vec_push(&l->tail, r);
        }
        if (l->moved && !l->all_new) vec_push(&l->fresh, r);
    }
    arena_reset(&l->a);
    return true;
}

/* The next n rows of the tree are as they were in memory, up to rowid max. */
static bool keep_rows(void *ud, uint64_t n, int64_t max) {
    Loader *l = ud;
    Table *t = l->t;
    if (!n) return true;
    /* they end where max is: usually n − 1 further on, else rows before
     * them are gone */
    size_t end = l->i + (size_t)n - 1;
    if (end >= t->rows.len || t->rows.items[end]->rowid != max) {
        size_t lo = l->i, hi = t->rows.len;
        while (lo < hi) {
            size_t mid = lo + (hi - lo) / 2;
            if (t->rows.items[mid]->rowid < max) lo = mid + 1;
            else hi = mid;
        }
        if (lo >= t->rows.len || t->rows.items[lo]->rowid != max || lo + 1 < l->i + n) return false;
        end = lo;
    }
    drop_until(l, end + 1 - (size_t)n);
    if (l->moved) {
        big_vec_reserve(&l->tail, l->tail.len + (size_t)n);
        memcpy(l->tail.items + l->tail.len, t->rows.items + l->i, sizeof(Row *) * (size_t)n);
        l->tail.len += (size_t)n;
    }
    l->i += (size_t)n;
    return true;
}

static void loader_finish(Loader *l) {
    Table *t = l->t;
    if (!l->patches.len && !l->tail.len && !l->dropped.len && !l->moved) return;
    if (l->all_new) { /* tail becomes the array */
        rows_free(t);
        t->rows.items = l->tail.items;
        t->rows.len = l->tail.len;
        t->rows.cap = l->tail.cap;
        memset(&l->tail, 0, sizeof l->tail);
        table_touch(t);
        t->ord = true; /* (as the tree) */
        t->ord_version = t->version;
        return;
    }
    rows_writable(t);
    for (size_t k = 0; k < l->patches.len; k++) {
        t->rows.items[l->patches.items[k].at] = l->patches.items[k].row;
        rows_put(t, l->patches.items[k].row);
    }
    if (l->moved) {
        t->rows.len = l->base;
        rows_reserve(t, l->base + l->tail.len);
        if (l->tail.len) memcpy(t->rows.items + l->base, l->tail.items, sizeof(Row *) * l->tail.len);
        t->rows.len = l->base + l->tail.len;
    }
    for (size_t k = 0; k < l->fresh.len; k++) rows_put(t, l->fresh.items[k]);
    for (size_t k = 0; k < l->dropped.len; k++) rows_gone(t, l->dropped.items[k]);
    table_touch_ordered(t);
}

/* A table of another branch in memory whose rows can start this one's
 * (the same table before the branches parted): its rows must be those of
 * the tree it names, and that tree must still be in the file. */
static const Table *branch_base(Db *db, const Table *t) {
    const Table *best = NULL;
    for (size_t k = 0; k < db->branches.len; k++) {
        const Branch *b = db->branches.items[k];
        if (k == db->cur_branch || b->mem_gen != b->cat_gen) continue;
        size_t it = 0;
        const HmEntry *e;
        while (hm_next(&b->cat.tables, &it, &e)) {
            const Table *x = e->value;
            if (x->uid != t->uid || table_cold(x) || __atomic_load_n(&x->mem_gen, __ATOMIC_ACQUIRE) < x->root_gen || x->ncols != t->ncols) continue;
            if (x->root == t->root) return x;
            best = x;
        }
    }
    return best;
}

typedef struct Shared {
    Db *db;
    const Table *base;
} Shared;

static bool in_base(void *ud, PageNo page, int64_t max) {
    const Shared *s = ud;
    return bt_holds(s->db->pager, s->base->root, page, false, max, false);
}

/* ---- a whole table, read on several threads ---- */

enum { PART_ROWS = 16384 }; /* (fewer are not worth a thread) */

typedef struct Part {
    Loader l;
    Pager *p;
    uint64_t from, n, got;
    Row **rows; /* the array for all of them */
    bool ok;
    THREADS_APART;
} Part;

static bool part_row(void *ud, int64_t rowid, const uint8_t *data, uint32_t len) {
    Part *p = ud;
    if (!decode_row(&p->l, data, len)) return false;
    p->rows[p->from + p->got++] = row_new_bulk(&p->l.bulk, p->l.t, p->l.vals, rowid);
    arena_reset(&p->l.a);
    return true;
}

static void *read_part(void *job) {
    Part *p = job;
    arena_init(&p->l.a, 16 * 1024);
    p->l.vals = xcalloc((size_t)p->l.t->ncols + 1, sizeof(Value));
    p->ok = bt_slice(p->p, p->l.t->root, p->from, p->n, part_row, p);
    row_bulk_end(&p->l.bulk);
    free(p->l.vals);
    arena_free(&p->l.a);
    return NULL;
}

/* All rows into l->tail, whose array is there; false: damaged. */
static bool read_parts(Pager *pager, Loader *l, int jobs) {
    const uint64_t rows = l->t->root_rows;
    Part *part = xcalloc((size_t)jobs, sizeof *part);
    for (int k = 0; k < jobs; k++) {
        const uint64_t from = rows * (uint64_t)k / (uint64_t)jobs;
        part[k] = (Part){.l = {.t = l->t}, .p = pager, .from = from, .n = rows * (uint64_t)(k + 1) / (uint64_t)jobs - from, .rows = l->tail.items};
    }
    threads_run(part, sizeof *part, jobs, read_part);
    bool ok = true;
    for (int k = 0; k < jobs; k++) {
        ok = ok && part[k].ok && (!k || l->tail.items[part[k].from - 1]->rowid < l->tail.items[part[k].from]->rowid);
    }
    for (int k = 0; k < jobs && !ok; k++) {
        for (uint64_t i = 0; i < part[k].got; i++) row_unref(l->tail.items[part[k].from + i]);
    }
    l->tail.len = ok ? (size_t)rows : 0;
    l->moved = true;
    free(part);
    return ok;
}

static int parts_of(const Table *t) {
    const uint64_t most = t->root_rows / PART_ROWS;
    const int n = threads_alone ? 1 : threads_max();
    return most < (uint64_t)n ? (int)most : n;
}

bool store_read_splits(const Table *t) { return t->root_rows / PART_ROWS > 1 && threads_max() > 1; }

bool store_read_rows(Db *db, Table *t) {
    Loader l = {.t = t};
    arena_init(&l.a, 16 * 1024);
    l.vals = xcalloc((size_t)t->ncols + 1, sizeof(Value));
    BtTree tree = {t->root, t->root_gen, t->root_rows};
    BtDelta cb = {.row = load_row, .keep = keep_rows, .ud = &l};
    uint64_t since = table_cold(t) ? 0 : t->mem_gen;
    const Table *base = table_cold(t) && t->root ? branch_base(db, t) : NULL;
    l.all_new = t->rows.len == 0 && !base;
    Shared sh = {db, base};
    if (base) {
        rows_share((Table *)base, t);
        cb.same = in_base;
        cb.same_ud = &sh;
    } else if (!since) {
        big_vec_reserve(&l.tail, t->root_rows < (1u << 26) ? (size_t)t->root_rows : 0);
    }
    const int parts = !base && !since && l.tail.cap >= t->root_rows ? parts_of(t) : 1;
    bool ok = (base && base->root == t->root) || (parts > 1 ? read_parts(db->pager, &l, parts) : bt_delta(db->pager, &tree, since, &cb));
    if (base && base->root == t->root) l.i = t->rows.len;
    row_bulk_end(&l.bulk);
    if (ok) {
        drop_until(&l, t->rows.len);
        loader_finish(&l);
        if (l.all_new) store_load_indexes(db, t);
        __atomic_store_n(&t->cold, false, __ATOMIC_RELEASE);
        __atomic_store_n(&t->mem_gen, db->view.gen, __ATOMIC_RELEASE); /* (last: others wait for it) */
    } else {
        for (size_t k = 0; k < l.patches.len; k++) row_unref(l.patches.items[k].row);
        for (size_t k = 0; k < l.fresh.len; k++) row_unref(l.fresh.items[k]);
        for (size_t k = 0; l.all_new && k < l.tail.len; k++) row_unref(l.tail.items[k]);
        if (base) rows_free(t); /* (cold as before) */
    }
    vec_free(&l.fresh);
    vec_free(&l.patches);
    big_vec_free(&l.tail);
    vec_free(&l.dropped);
    free(l.vals);
    arena_free(&l.a);
    return ok;
}
