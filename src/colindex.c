#include "colindex.h"

#include "bigmem.h"

#include <stdio.h>
#include <stdlib.h>
#include <pthread.h>
#include <string.h>

#include "cacheset.h"
#include "util.h"

/* An index is used at any size, as SQLite does (row order then follows
 * the index, as SQLite's); up to COLIDX_EAGER rows it is built on the
 * first want (cheap), above only on the second at one table version, so
 * alternating writes and lookups on big tables stay at scan speed. */
#define COLIDX_MIN_ROWS 1
#define COLIDX_EAGER 4096

/* The index a lookup on col uses: the first key (PRIMARY KEY, UNIQUE,
 * unique index) starting with col, else the first plain index. */
static const TableKey *key_for(const Table *t, int col) {
    for (size_t i = 0; i < t->keys.len; i++) {
        if (t->keys.items[i].n > 0 && t->keys.items[i].cols[0] == col) return &t->keys.items[i];
    }
    for (size_t i = 0; i < t->indexes.len; i++) {
        if (t->indexes.items[i].n > 0 && t->indexes.items[i].cols[0] == col) return &t->indexes.items[i];
    }
    /* (auto_keys: other threads may add entries meanwhile, colidx_auto_add) */
    size_t n = __atomic_load_n(&t->auto_keys.len, __ATOMIC_ACQUIRE);
    for (size_t i = 0; i < n; i++) {
        if (t->auto_keys.items[i].cols[0] == col) return &t->auto_keys.items[i];
    }
    return NULL;
}

/* Several sessions may read a table at once and each may want an automatic
 * index: one adds at a time, the array has room for every column from its
 * first entry on and so never moves while others walk it or hold a key of
 * it, and an entry is complete before the count says it is there. */
static pthread_mutex_t auto_mu = PTHREAD_MUTEX_INITIALIZER;

void colidx_auto_add(Table *t, int col) {
    pthread_mutex_lock(&auto_mu);
    size_t n = t->auto_keys.len;
    bool have = false;
    for (size_t i = 0; i < n && !have; i++) have = t->auto_keys.items[i].cols[0] == col;
    if (!have && n == t->auto_keys.cap && (n == 0 || !rows_threaded)) {
        /* (empty: nobody looks at it; else only when this is the one thread) */
        size_t cap = t->ncols > 0 ? (size_t)t->ncols : 1;
        if (cap <= n) cap = n + 1;
        t->auto_keys.items = xrealloc(t->auto_keys.items, sizeof(TableKey) * cap);
        t->auto_keys.cap = cap;
    }
    if (!have && n < t->auto_keys.cap) {
        TableKey k = {.cols = xmalloc(sizeof(int)), .n = 1}; /* automatic: never listed */
        k.cols[0] = col;
        t->auto_keys.items[n] = k;
        __atomic_store_n(&t->auto_keys.len, n + 1, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&auto_mu);
}

bool colidx_covers(const Table *t, int col) {
    return key_for(t, col) != NULL;
}

const TableKey *colidx_of(const Table *t, int col) {
    const TableKey *k = key_for(t, col);
    size_t n = __atomic_load_n(&t->auto_keys.len, __ATOMIC_ACQUIRE);
    for (size_t i = 0; i < n; i++) {
        if (&t->auto_keys.items[i] == k) return NULL;
    }
    return k;
}

void colidx_describe(const Table *t, int col, char *buf, size_t n) {
    const TableKey *k = key_for(t, col);
    if (k && k->name) {
        snprintf(buf, n, "INDEX %s", k->name);
        return;
    }
    for (size_t i = 0; k && i < t->keys.len; i++) {
        if (&t->keys.items[i] == k) {
            snprintf(buf, n, "INDEX sqlite_autoindex_%s_%zu", t->name, i + 1);
            return;
        }
    }
    snprintf(buf, n, "AUTOMATIC INDEX");
}

typedef struct {
    const Row *r;
    uint32_t pos;
    uint64_t p;      /* key_prefix of the first key column */
} SortItem;

/* An 8-byte prefix that keeps value_compare's order (a < b ⇒ p(a) ≤
 * p(b), equal values give equal prefixes): type class (NULL, number,
 * text, blob, vector) in the top 3 bits, then the number as an ordered
 * double, or the first 7 bytes. Different prefixes decide a comparison
 * without reading the row; equal ones need the values. */
uint64_t colidx_prefix(Value v) {
    switch (v.type) {
    case VT_NULL: return 0;
    case VT_INT:
    case VT_REAL: {
        double d = v.type == VT_INT ? (double)v.u.i : v.u.r; /* (rounding keeps ≤) */
        if (d == 0) d = 0; /* −0 = 0 */
        uint64_t u;
        memcpy(&u, &d, sizeof u);
        u = (u >> 63) ? ~u : u | (1ull << 63);
        return (1ull << 61) | (u >> 3);
    }
    case VT_TEXT:
    case VT_BLOB: {
        /* 7 bytes, then the length (8 = longer): byte order, then shorter
         * first, as value_compare; a key of up to 7 bytes is all there */
        uint64_t p = 0;
        for (uint32_t i = 0; i < 7 && i < v.n; i++) p |= (uint64_t)(uint8_t)v.u.s[i] << (8 * (6 - i));
        return ((v.type == VT_TEXT ? 2ull : 3ull) << 61) | (p << 5) | (v.n < 8 ? v.n : 8);
    }
    case VT_VECTOR: return 4ull << 61;
    }
    return 0;
}

/* Equal prefixes of a text or blob of up to 7 bytes are equal keys:
 * no row needs reading to compare them. */
static bool prefix_whole(uint64_t p) { return (p >> 62) == 1 && (p & 31) < 8; }

/* An integer whose double has nothing in the 3 bits the prefix leaves out. */
static bool small_int(Value v) {
    const int64_t most = (int64_t)1 << 50;
    if (v.type == VT_INT) return v.u.i >= -most && v.u.i <= most;
    return v.type == VT_REAL && v.u.r >= (double)-most && v.u.r <= (double)most && v.u.r == (double)(int64_t)v.u.r;
}

/* The prefix of key decides alone which entries of ci are equal to it. */
static bool key_whole(const ColIndex *ci, Value key, uint64_t kp) { return prefix_whole(kp) || (ci->ints && small_int(key)); }

static _Thread_local const TableKey *sort_key; /* for cmp_item (qsort has no context) */
static _Thread_local bool sort_ints, sort_by_pos; /* (ColIndex.ints; the rows are in rowid order) */

/* Index order: all index columns, then rowid, as SQLite's index lookups
 * return rows. */
static int cmp_item(const void *a, const void *b) {
    uint64_t pa = ((const SortItem *)a)->p, pb = ((const SortItem *)b)->p;
    if (pa != pb) return pa < pb ? -1 : 1;
    const Row *x = ((const SortItem *)a)->r, *y = ((const SortItem *)b)->r;
    const bool whole = prefix_whole(pa) || (sort_ints && (pa >> 61) <= 1); /* (NULL, a number) */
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

static _Thread_local const Table *sort_rows; /* for cmp_pos */

/* Positions of rows equal in the first key column, in index order. */
static int cmp_pos(const void *a, const void *b) {
    const Row *x = sort_rows->rows.items[*(const uint32_t *)a], *y = sort_rows->rows.items[*(const uint32_t *)b];
    for (int j = 1; j < sort_key->n; j++) {
        int c = value_compare(x->vals[sort_key->cols[j]], y->vals[sort_key->cols[j]]);
        if (c) return c;
    }
    return (x->rowid > y->rowid) - (x->rowid < y->rowid);
}

static bool same_cols(const ColIndex *ci, const TableKey *k) {
    return ci->nkey == k->n && memcmp(ci->key, k->cols, sizeof(int) * (size_t)k->n) == 0;
}

static _Thread_local bool made;

bool colidx_made(void) {
    bool m = made;
    made = false;
    return m;
}

/* Positions of indexes built again while they were valid: a scan of the
 * running statement may still read them (an index that rows were appended
 * to answers its first lookup as it is, and is built anew by a second), so
 * they go when the statement ends. */
typedef struct Kept {
    ColIndex was;
    struct Kept *next;
} Kept;
static _Thread_local Kept *kept;

/* ci lets go of its positions (the last one frees them). */
static void data_release(ColIndex *ci) {
    if (ci->refs && __atomic_sub_fetch(ci->refs, 1, __ATOMIC_ACQ_REL) == 0) {
        mem_free(ci->pos);
        mem_free(ci->pfx);
        free(ci->refs);
    }
    ci->pos = NULL;
    ci->pfx = NULL;
    ci->refs = NULL;
}

static void data_keep(ColIndex *ci) {
    Kept *k = xcalloc(1, sizeof *k);
    k->was.pos = ci->pos, k->was.pfx = ci->pfx, k->was.refs = ci->refs;
    k->next = kept;
    kept = k;
    ci->pos = NULL, ci->pfx = NULL, ci->refs = NULL;
}

void colidx_statement_end(void) {
    while (kept) {
        Kept *k = kept;
        kept = k->next;
        data_release(&k->was);
        free(k);
    }
}

void colidx_free_all(ColIndex *first) {
    for (ColIndex *ci = first, *next; ci; ci = next) {
        next = ci->next;
        data_release(ci);
        free(ci->key);
        free(ci->gone);
        free(ci);
    }
}

void colidx_deleted(Table *t, uint64_t v_start, size_t old_len, const size_t *pos, size_t n) {
    for (ColIndex *ci = t->colidx; ci; ci = ci->next) {
        if (!ci->pos || ci->version != v_start || ci->nrows - ci->ngone != old_len || ci->ngone + n > 1024 + ci->nrows / 256) {
            continue; /* (stale, rows appended since, or so many that building it again pays) */
        }
        uint32_t *g = xmalloc(sizeof *g * (ci->ngone + n + 1));
        size_t m = 0, k = 0, idx = 0, cur = 0;
        for (size_t i = 0; i < n; i++) { /* the deleted ones, numbered as in ci->pos, merged with those before */
            idx += pos[i] - cur; /* (the positions between, which are no gone ones) */
            cur = pos[i];
            while (k < ci->ngone && ci->gone[k] <= idx) g[m++] = ci->gone[k++], idx++;
            g[m++] = (uint32_t)idx;
        }
        while (k < ci->ngone) g[m++] = ci->gone[k++];
        free(ci->gone);
        ci->gone = g;
        ci->ngone = m;
        ci->version = t->version;
    }
}

/* ci with its deleted rows taken out (new arrays: the old ones may be
 * shared). */
static void take_out(ColIndex *ci) {
    uint32_t *to = xmalloc(sizeof *to * (ci->nrows + 1)); /* old position → new one */
    for (size_t p = 0, k = 0, shift = 0; p < ci->nrows; p++) {
        if (k < ci->ngone && ci->gone[k] == p) {
            to[p] = UINT32_MAX;
            k++, shift++;
        } else {
            to[p] = (uint32_t)(p - shift);
        }
    }
    const size_t n = ci->nrows - ci->ngone;
    uint32_t *pos = mem_alloc(sizeof *pos * (n + 1));
    uint64_t *pfx = mem_alloc(sizeof *pfx * (n + 1));
    size_t m = 0;
    for (size_t i = 0; i < ci->nrows; i++) {
        const uint32_t p = to[ci->pos[i]];
        if (p == UINT32_MAX) continue;
        pos[m] = p;
        pfx[m++] = ci->pfx[i];
    }
    free(to);
    data_release(ci);
    ci->pos = pos;
    ci->pfx = pfx;
    ci->refs = xmalloc(sizeof *ci->refs);
    *ci->refs = 1;
    ci->nrows = n;
    free(ci->gone);
    ci->gone = NULL;
    ci->ngone = 0;
}

/* A node for col in front of t's others (the first one counts). */
static ColIndex *new_node(Table *t, int col) {
    ColIndex *ci = xcalloc(1, sizeof *ci);
    ci->col = col;
    ci->version = UINT64_MAX;
    ci->next = t->colidx;
    __atomic_store_n(&t->colidx, ci, __ATOMIC_RELEASE);
    return ci;
}

static void build(Table *t, ColIndex *ci, const TableKey *k);

/* The index of col built now. With other threads about (the server), a
 * node in the list is never changed but its version: they read it without
 * a lock (also one whose rows were appended to since, with_tail, and
 * table_clone), so a new node is built and put in front; the old ones go
 * with the table. */
static ColIndex *build_node(Table *t, ColIndex *ci, int col, const TableKey *k) {
    if (!rows_threaded) {
        build(t, ci, k);
        return ci;
    }
    ColIndex *n = xcalloc(1, sizeof *n);
    n->col = col;
    build(t, n, k);
    n->next = t->colidx;
    __atomic_store_n(&t->colidx, n, __ATOMIC_RELEASE);
    return n;
}

void colidx_clone(Table *c, const Table *t) {
    ColIndex **tail = &c->colidx;
    for (const ColIndex *ci = __atomic_load_n(&t->colidx, __ATOMIC_ACQUIRE); ci; ci = ci->next) {
        bool seen = false; /* (only the first node of a column counts) */
        for (const ColIndex *x = c->colidx; x && !seen; x = x->next) seen = x->col == ci->col;
        if (seen || !ci->pos || __atomic_load_n(&ci->version, __ATOMIC_ACQUIRE) != t->version || ci->nrows > t->rows.len ||
            ci->ngone) {
            continue;
        }
        ColIndex *n = xcalloc(1, sizeof *n);
        n->col = ci->col;
        n->key = xmalloc(sizeof(int) * (size_t)ci->nkey);
        memcpy(n->key, ci->key, sizeof(int) * (size_t)ci->nkey);
        n->nkey = ci->nkey;
        n->nrows = ci->nrows;
        n->pos = ci->pos;
        n->pfx = ci->pfx;
        n->refs = ci->refs;
        n->ints = ci->ints;
        __atomic_add_fetch(n->refs, 1, __ATOMIC_RELAXED);
        n->version = c->version; /* (the same rows at its version) */
        *tail = n;
        tail = &n->next;
    }
}

static void build(Table *t, ColIndex *ci, const TableKey *k) {
    if (t->uid && t->rows.len >= LARGE_TABLE_ROWS && colidx_of(t, k->cols[0]) == k) made = true;
    size_t n = t->rows.len;
    SortItem *items = mem_alloc(sizeof(SortItem) * (n + 1));
    bool ints = true, ordered = true;
    for (size_t i = 0; i < n; i++) {
        const Value v = t->rows.items[i]->vals[k->cols[0]];
        items[i].r = t->rows.items[i];
        items[i].pos = (uint32_t)i;
        items[i].p = colidx_prefix(v);
        ints = ints && ((v.type != VT_INT && v.type != VT_REAL) || small_int(v));
        ordered = ordered && (!i || items[i - 1].r->rowid < items[i].r->rowid);
    }
    ci->ints = sort_ints = ints;
    sort_by_pos = ordered;
    sort_key = k;
    qsort(items, n, sizeof(SortItem), cmp_item);
    if (ci->pos && ci->version == t->version) data_keep(ci);
    else data_release(ci);
    free(ci->gone); /* (a node made again: rows deleted before are in no position now) */
    ci->gone = NULL;
    ci->ngone = 0;
    ci->pos = mem_alloc(sizeof(uint32_t) * (n + 1));
    ci->pfx = mem_alloc(sizeof(uint64_t) * (n + 1));
    ci->refs = xmalloc(sizeof *ci->refs);
    *ci->refs = 1;
    for (size_t i = 0; i < n; i++) {
        ci->pos[i] = items[i].pos;
        ci->pfx[i] = items[i].p;
    }
    mem_free(items);
    if (!ci->key || !same_cols(ci, k)) { /* (else a scan may still hold it: Scan.ix_key) */
        free(ci->key);
        ci->key = xmalloc(sizeof(int) * (size_t)k->n);
        memcpy(ci->key, k->cols, sizeof(int) * (size_t)k->n);
        ci->nkey = k->n;
    }
    ci->nrows = n;
    __atomic_store_n(&ci->version, t->version, __ATOMIC_RELEASE);
}

static ColIndex *fresh_index(const Table *t, int col, const TableKey *k) {
    ColIndex *ci = __atomic_load_n(&t->colidx, __ATOMIC_ACQUIRE);
    for (; ci; ci = ci->next) {
        if (ci->col == col) break;
    }
    if (!ci || __atomic_load_n(&ci->version, __ATOMIC_ACQUIRE) != t->version || ci->ngone) return NULL;
    return ci->nrows == t->rows.len && same_cols(ci, k) ? ci : NULL;
}

/* Builds the index of col if it was wanted before at this version, else
 * notes that it is wanted. */
static ColIndex *make_index(Table *t, int col, const TableKey *k) {
    ColIndex *ci = t->colidx;
    while (ci && ci->col != col) ci = ci->next;
    if (!ci) ci = new_node(t, col);
    if ((!ci->wanted || ci->wanted_at != t->version) && t->rows.len > COLIDX_EAGER) {
        ci->wanted = true;
        ci->wanted_at = t->version;
        return NULL;
    }
    return build_node(t, ci, col, k);
}

/* The valid index of col, built now if it was wanted before at this
 * version; NULL if a scan should be used this time. */
static ColIndex *usable(Table *t, int col) {
    size_t min = t->auto_index ? 16 : COLIDX_MIN_ROWS;
    if (t->rows.len < min || t->rows.len > UINT32_MAX || col < 0 || col >= t->ncols) return NULL;
    const TableKey *k = key_for(t, col);
    if (!k) return NULL;
    ColIndex *ci = fresh_index(t, col, k);
    if (ci) return ci;
    /* made or built by one thread at a time (several may read a committed
     * table; its indexes are never changed once built) */
    CacheSet *cs = rows_threaded ? cacheset_share(t) : NULL;
    if (cs) cache_build_lock(cs);
    ci = fresh_index(t, col, k);
    ColIndex *x = __atomic_load_n(&t->colidx, __ATOMIC_ACQUIRE);
    while (!ci && x && x->col != col) x = x->next;
    if (!ci && x && x->pos && x->ngone && x->version == t->version && x->nrows - x->ngone <= t->rows.len && same_cols(x, k)) {
        if (rows_threaded) { /* (a node others may read is not changed) */
            ColIndex *n = new_node(t, col);
            n->key = xmalloc(sizeof(int) * (size_t)x->nkey);
            memcpy(n->key, x->key, sizeof(int) * (size_t)x->nkey);
            n->nkey = x->nkey;
            n->nrows = x->nrows;
            n->pos = x->pos, n->pfx = x->pfx, n->refs = x->refs, n->ints = x->ints;
            __atomic_add_fetch(n->refs, 1, __ATOMIC_RELAXED);
            n->gone = xmalloc(sizeof *n->gone * (x->ngone + 1));
            memcpy(n->gone, x->gone, sizeof *n->gone * x->ngone);
            n->ngone = x->ngone;
            x = n;
        }
        take_out(x);
        __atomic_store_n(&x->version, t->version, __ATOMIC_RELEASE);
        ci = fresh_index(t, col, k); /* (NULL with rows appended since: with_tail) */
        if (cs) cache_build_unlock(cs);
        cacheset_release(cs);
        return ci;
    }
    if (!ci) ci = make_index(t, col, k);
    if (cs) cache_build_unlock(cs);
    cacheset_release(cs);
    return ci;
}

const ColIndex *colidx_built(const Table *t, const TableKey *k) {
    int col = k->n > 0 ? k->cols[0] : -1;
    return col >= 0 && key_for(t, col) == k ? fresh_index(t, col, k) : NULL;
}

void colidx_build_now(Table *t, int col) {
    if (!usable(t, col)) usable(t, col); /* the second want builds it */
}

/* First position whose value is >= key (or > key when after). */
static size_t bound(const Table *t, const ColIndex *ci, Value key, bool after) {
    size_t lo = 0, hi = ci->nrows;
    uint64_t kp = colidx_prefix(key);
    const bool whole = key_whole(ci, key, kp);
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        uint64_t p = ci->pfx[mid];
        int c = p != kp ? (p < kp ? -1 : 1)
                : whole ? 0
                : value_compare(t->rows.items[ci->pos[mid]]->vals[ci->col], key);
        if (c < 0 || (after && c == 0)) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

/* The index of col built before rows were appended to t (table_insert_bulk
 * keeps its version: the positions it has stay right), if those are few
 * enough to be looked at one by one; when more came, it is built again. */
static ColIndex *with_tail(Table *t, int col) {
    const TableKey *k = key_for(t, col);
    ColIndex *ci = __atomic_load_n(&t->colidx, __ATOMIC_ACQUIRE);
    while (ci && ci->col != col) ci = ci->next;
    if (!k || !ci || !ci->pos || __atomic_load_n(&ci->version, __ATOMIC_ACQUIRE) != t->version || ci->nrows >= t->rows.len ||
        ci->ngone || !same_cols(ci, k) || t->rows.len > UINT32_MAX) {
        return NULL;
    }
    if (t->rows.len - ci->nrows <= 1024 + ci->nrows / 1024) return ci;
    CacheSet *cs = rows_threaded ? cacheset_share(t) : NULL;
    if (cs) cache_build_lock(cs);
    if (__atomic_load_n(&ci->version, __ATOMIC_ACQUIRE) == t->version && ci->nrows < t->rows.len) ci = build_node(t, ci, col, k);
    if (cs) cache_build_unlock(cs);
    cacheset_release(cs);
    return ci;
}

/* The first entry from lo on (the first that may have it) without the
 * prefix kp: steps that double, then a binary search in the last one. */
static size_t prefix_end(const ColIndex *ci, size_t lo, uint64_t kp) {
    const size_t n = ci->nrows;
    if (lo >= n || ci->pfx[lo] != kp) return lo;
    size_t a = lo, step = 1; /* entry a has it */
    while (a + step < n && ci->pfx[a + step] == kp) a += step, step *= 2;
    size_t b = a + step < n ? a + step : n; /* entry b (or the end) does not */
    while (b - a > 1) {
        const size_t mid = a + (b - a) / 2;
        if (ci->pfx[mid] == kp) a = mid;
        else b = mid;
    }
    return b;
}

bool colidx_equal(Table *t, int col, Value key, Arena *a, const uint32_t **pos, size_t *n) {
    ColIndex *ci = usable(t, col);
    if (!ci) ci = with_tail(t, col);
    if (!ci) return false;
    size_t lo = bound(t, ci, key, false), hi = lo;
    uint64_t kp = colidx_prefix(key);
    const bool ends = key_whole(ci, key, kp), whole = prefix_whole(kp); /* (whole: also for rows appended since) */
    if (ends) hi = prefix_end(ci, lo, kp);
    while (!ends && hi < ci->nrows && ci->pfx[hi] == kp &&
           value_compare(t->rows.items[ci->pos[hi]]->vals[ci->col], key) == 0) {
        hi++;
    }
    *pos = ci->pos + lo;
    *n = hi - lo;
    uint32_t *all = NULL;
    for (size_t r = ci->nrows; r < t->rows.len; r++) { /* (appended since) */
        const Value v = t->rows.items[r]->vals[ci->col];
        if (colidx_prefix(v) != kp || !(whole || value_compare(v, key) == 0)) continue;
        if (!all) {
            all = arena_alloc_raw(a, sizeof *all * (*n + t->rows.len - r + 1));
            if (*n) memcpy(all, *pos, sizeof *all * *n);
            *pos = all;
        }
        all[(*n)++] = (uint32_t)r;
    }
    if (all && ci->nkey > 1) { /* (in the order of the other index columns, then rowid) */
        sort_key = key_for(t, col);
        sort_rows = t;
        qsort(all, *n, sizeof *all, cmp_pos);
    }
    return true;
}

bool colidx_range(Table *t, int col, const Value *lo, bool lo_strict, const Value *hi, bool hi_strict,
                  const uint32_t **pos, size_t *n) {
    ColIndex *ci = usable(t, col);
    if (!ci) return false;
    *pos = ci->pos;
    *n = 0;
    if ((lo && lo->type == VT_NULL) || (hi && hi->type == VT_NULL)) return true;
    size_t from = lo ? bound(t, ci, *lo, lo_strict) : 0, to = hi ? bound(t, ci, *hi, !hi_strict) : ci->nrows;
    if (to > from) {
        *pos = ci->pos + from;
        *n = to - from;
    }
    return true;
}

size_t colidx_first_keys(const Table *t, int col, bool back, size_t keys, size_t most) {
    const ColIndex *ci = __atomic_load_n(&t->colidx, __ATOMIC_ACQUIRE);
    while (ci && ci->col != col) ci = ci->next;
    if (!ci || !ci->pfx || keys > 4096 || __atomic_load_n(&ci->version, __ATOMIC_ACQUIRE) != t->version) return SIZE_MAX;
    size_t i = 0; /* entries gone past, all of whole keys */
    for (size_t k = 0; k < keys; k++) {
        if (i >= ci->nrows || i > most) return SIZE_MAX;
        const Value v = t->rows.items[ci->pos[back ? ci->nrows - 1 - i : i]]->vals[ci->col];
        i = back ? ci->nrows - bound(t, ci, v, false) : bound(t, ci, v, true);
    }
    return i <= most ? i : SIZE_MAX;
}

const int *colidx_key(const Table *t, int col, int *n) {
    for (const ColIndex *ci = __atomic_load_n(&t->colidx, __ATOMIC_ACQUIRE); ci; ci = ci->next) {
        if (ci->col == col && __atomic_load_n(&ci->version, __ATOMIC_ACQUIRE) == t->version) {
            *n = ci->nkey;
            return ci->key;
        }
    }
    return NULL;
}

bool colidx_rowid_ordered(Table *t) {
    if (__atomic_load_n(&t->ord_version, __ATOMIC_ACQUIRE) == t->version) return __atomic_load_n(&t->ord, __ATOMIC_RELAXED);
    bool ord = true;
    for (size_t i = 1; i < t->rows.len && ord; i++) ord = t->rows.items[i - 1]->rowid < t->rows.items[i]->rowid;
    __atomic_store_n(&t->ord, ord, __ATOMIC_RELAXED); /* (threads that check at once write the same) */
    __atomic_store_n(&t->ord_version, t->version, __ATOMIC_RELEASE);
    return ord;
}

/* First position whose rowid compares > key (after) or >= key. Integer
 * keys compare as integers, and rowids that are dense (rowid = position
 * + first rowid, the usual INTEGER PRIMARY KEY table) are found by one
 * probe: a join's rowid lookup per outer row was ~10 binary-search steps,
 * each a row block miss and a value_compare. */
static size_t rowid_bound(const Table *t, Value key, bool after) {
    size_t lo = 0, hi = t->rows.len;
    if (key.type == VT_INT && hi) {
        int64_t k = key.u.i, r0 = t->rows.items[0]->rowid;
        if (k >= r0 && (uint64_t)k - (uint64_t)r0 < hi) {
            size_t g = (size_t)((uint64_t)k - (uint64_t)r0);
            if (t->rows.items[g]->rowid == k) return after ? g + 1 : g; /* rowids are unique and ascending */
        }
        while (lo < hi) {
            size_t mid = lo + (hi - lo) / 2;
            int64_t r = t->rows.items[mid]->rowid;
            if (r < k || (after && r == k)) lo = mid + 1;
            else hi = mid;
        }
        return lo;
    }
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        int c = value_compare(v_int(t->rows.items[mid]->rowid), key);
        if (c < 0 || (after && c == 0)) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

bool colidx_rowid_span(Table *t, const Value *lo, bool lo_strict, const Value *hi, bool hi_strict, size_t *from,
                       size_t *to) {
    if (!colidx_rowid_ordered(t)) return false;
    if ((lo && lo->type == VT_NULL) || (hi && hi->type == VT_NULL)) {
        *from = *to = 0;
        return true;
    }
    *from = lo ? rowid_bound(t, *lo, lo_strict) : 0;
    *to = hi ? rowid_bound(t, *hi, !hi_strict) : t->rows.len;
    if (*to < *from) *to = *from;
    return true;
}
