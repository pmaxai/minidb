#include "colindex.h"

#include "bigmem.h"
#include "colindex_int.h"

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
#ifndef COLIDX_EAGER /* (small in tests of what larger tables do: tools/small_limits.sh) */
#define COLIDX_EAGER 4096
#endif

/* The index a lookup on col uses: the first key (PRIMARY KEY, UNIQUE,
 * unique index) starting with col, else the first plain index. */
const TableKey *colidx_key_for(const Table *t, int col) {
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
    return colidx_key_for(t, col) != NULL;
}

const TableKey *colidx_of(const Table *t, int col) {
    const TableKey *k = colidx_key_for(t, col);
    size_t n = __atomic_load_n(&t->auto_keys.len, __ATOMIC_ACQUIRE);
    for (size_t i = 0; i < n; i++) {
        if (&t->auto_keys.items[i] == k) return NULL;
    }
    return k;
}

void colidx_describe(const Table *t, int col, char *buf, size_t n) { colidx_describe_key(t, colidx_key_for(t, col), buf, n); }

void colidx_describe_key(const Table *t, const TableKey *k, char *buf, size_t n) {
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

bool colidx_value_whole(Value v) { return v.type == VT_NULL || prefix_whole(colidx_prefix(v)) || small_int(v); }

/* The prefix of key decides alone which entries of ci are equal to it. */
bool colidx_key_whole(const ColIndex *ci, Value key, uint64_t kp) { return !kp || prefix_whole(kp) || (ci->ints && small_int(key)); }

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

void colidx_sort(SortItem *items, size_t n, const TableKey *k, bool ints, bool by_pos) {
    colidx_sort_by(k, ints, by_pos);
    qsort(items, n, sizeof *items, colidx_cmp);
}

SortItem colidx_item(const Table *t, const TableKey *k, size_t pos, bool *ints) {
    const Row *r = t->rows.items[pos];
    const Value v = r->vals[k->cols[0]];
    *ints = *ints && ((v.type != VT_INT && v.type != VT_REAL) || small_int(v));
    return (SortItem){r, (uint32_t)pos, colidx_prefix(v)};
}

static bool same_cols(const ColIndex *ci, const TableKey *k) {
    return ci->nkey == k->n && memcmp(ci->key, k->cols, sizeof(int) * (size_t)k->n) == 0;
}

static _Thread_local bool made;

void colidx_note_made(void) { made = true; }

bool colidx_made(void) {
    bool m = made;
    made = false;
    return m;
}

/* Positions of indexes made anew while they were valid: a scan of the
 * running statement may still read them (an index that rows were appended
 * to answers its first lookups as it is, and is put right by a later one),
 * so they go when the statement ends. */
typedef struct Kept {
    ColIndex was;
    struct Kept *next;
} Kept;
static _Thread_local Kept *kept;
static _Thread_local uint64_t statement = 1;

uint64_t colidx_statement(void) { return statement; }

/* ci lets go of its positions (the last one frees them). */
void colidx_data_release(ColIndex *ci) {
    if (ci->refs && __atomic_sub_fetch(ci->refs, 1, __ATOMIC_ACQ_REL) == 0) {
        mem_free(ci->pos);
        mem_free(ci->pfx);
        free(ci->refs);
    }
    ci->pos = NULL;
    ci->pfx = NULL;
    ci->refs = NULL;
}

void colidx_data_keep(ColIndex *ci) {
    Kept *k = xcalloc(1, sizeof *k);
    k->was.pos = ci->pos, k->was.pfx = ci->pfx, k->was.refs = ci->refs;
    k->next = kept;
    kept = k;
    ci->pos = NULL, ci->pfx = NULL, ci->refs = NULL;
}

void colidx_statement_end(void) {
    statement++;
    while (kept) {
        Kept *k = kept;
        kept = k->next;
        colidx_data_release(&k->was);
        free(k);
    }
}

void colidx_free_all(ColIndex *first) {
    for (ColIndex *ci = first, *next; ci; ci = next) {
        next = ci->next;
        colidx_data_release(ci);
        free(ci->key);
        free(ci->gone);
        free(ci->redo);
        free(ci);
    }
}

/* A node for index k; its key stays the same for good (scans hold it: Scan.ix_key). */
static ColIndex *node_for(const TableKey *k) {
    ColIndex *ci = xcalloc(1, sizeof *ci);
    ci->col = k->cols[0];
    ci->nkey = k->n;
    ci->key = xmalloc(sizeof(int) * (size_t)k->n);
    memcpy(ci->key, k->cols, sizeof(int) * (size_t)k->n);
    return ci;
}

/* … in front of t's others (the first one of a key counts). */
static ColIndex *new_node(Table *t, const TableKey *k) {
    ColIndex *ci = node_for(k);
    ci->version = UINT64_MAX;
    ci->next = t->colidx;
    __atomic_store_n(&t->colidx, ci, __ATOMIC_RELEASE);
    return ci;
}

static void build(Table *t, ColIndex *ci, const TableKey *k);

/* The index k built now. With other threads about (the server), a
 * node in the list is never changed but its version: they read it without
 * a lock (also one that is behind the rows, view_pays, and
 * table_clone), so a new node is built and put in front; the old ones go
 * with the table. */
static ColIndex *build_node(Table *t, ColIndex *ci, const TableKey *k) {
    if (!rows_threaded) {
        build(t, ci, k);
        return ci;
    }
    ColIndex *n = node_for(k);
    n->built = true;
    build(t, n, k);
    n->next = t->colidx;
    __atomic_store_n(&t->colidx, n, __ATOMIC_RELEASE);
    return n;
}

static uint32_t *notes_copy(const uint32_t *a, size_t n) {
    if (!n) return NULL;
    uint32_t *b = xmalloc(sizeof *b * n);
    memcpy(b, a, sizeof *b * n);
    return b;
}

void colidx_clone(Table *c, const Table *t) {
    ColIndex **tail = &c->colidx;
    for (const ColIndex *ci = __atomic_load_n(&t->colidx, __ATOMIC_ACQUIRE); ci; ci = ci->next) {
        const TableKey k = {.cols = ci->key, .n = ci->nkey};
        bool seen = false; /* (only the first node of a key counts) */
        for (const ColIndex *x = c->colidx; x && !seen; x = x->next) seen = same_cols(x, &k);
        if (seen) continue;
        ColIndex *n = node_for(&k);
        n->wants = __atomic_load_n(&ci->wants, __ATOMIC_RELAXED);
        n->built = __atomic_load_n(&ci->built, __ATOMIC_RELAXED);
        *tail = n;
        tail = &n->next;
        if (!ci->pos || __atomic_load_n(&ci->version, __ATOMIC_ACQUIRE) != t->version || colidx_old(ci) > t->rows.len) {
            n->version = UINT64_MAX;
            continue;
        }
        n->nrows = ci->nrows;
        n->pos = ci->pos;
        n->pfx = ci->pfx;
        n->refs = ci->refs;
        n->cap = ci->cap;
        n->ints = ci->ints;
        n->gone = notes_copy(ci->gone, ci->ngone);
        n->ngone = ci->ngone;
        n->redo = notes_copy(ci->redo, ci->nredo);
        n->nredo = ci->nredo;
        __atomic_add_fetch(n->refs, 1, __ATOMIC_RELAXED);
        n->version = c->version; /* (the same rows at its version) */
    }
}

static bool automatic(const Table *t, const TableKey *k) {
    const size_t n = __atomic_load_n(&t->auto_keys.len, __ATOMIC_ACQUIRE);
    return n && k >= t->auto_keys.items && k < t->auto_keys.items + n;
}

static void build(Table *t, ColIndex *ci, const TableKey *k) {
    if (t->uid && t->rows.len >= LARGE_TABLE_ROWS && !automatic(t, k)) made = true;
    size_t n = t->rows.len;
    SortItem *items = mem_alloc(sizeof(SortItem) * (n + 1));
    bool ints = true, ordered = true;
    for (size_t i = 0; i < n; i++) {
        items[i] = colidx_item(t, k, i, &ints);
        ordered = ordered && (!i || items[i - 1].r->rowid < items[i].r->rowid);
    }
    ci->ints = ints;
    colidx_sort(items, n, k, ints, ordered);
    if (ci->pos && ci->version == t->version) colidx_data_keep(ci);
    else colidx_data_release(ci);
    free(ci->gone); /* (a node made again: what was noted before is in it now) */
    free(ci->redo);
    ci->gone = ci->redo = NULL;
    ci->ngone = ci->nredo = 0;
    ci->used = 0;
    ci->looked = 0;
    ci->cap = n + n / 8 + 64;
    ci->pos = mem_alloc(sizeof(uint32_t) * ci->cap);
    ci->pfx = mem_alloc(sizeof(uint64_t) * ci->cap);
    ci->refs = xmalloc(sizeof *ci->refs);
    *ci->refs = 1;
    for (size_t i = 0; i < n; i++) {
        ci->pos[i] = items[i].pos;
        ci->pfx[i] = items[i].p;
    }
    mem_free(items);
    ci->nrows = n;
    __atomic_store_n(&ci->version, t->version, __ATOMIC_RELEASE);
}

static ColIndex *first_node(const Table *t, const TableKey *k) {
    ColIndex *ci = __atomic_load_n(&t->colidx, __ATOMIC_ACQUIRE);
    while (ci && !same_cols(ci, k)) ci = ci->next;
    return ci;
}

/* Does ci hold the rows of t, with what it notes (colindex_int.h)? */
static bool valid(const Table *t, const ColIndex *ci) {
    return ci && __atomic_load_n(&ci->version, __ATOMIC_ACQUIRE) == t->version && ci->pos && colidx_old(ci) <= t->rows.len;
}

/* n more rows looked at because ci is behind; all of them so far. */
size_t colidx_looked_at(ColIndex *ci, size_t n) {
    if (rows_threaded) return __atomic_add_fetch(&ci->looked, n, __ATOMIC_RELAXED);
    return ci->looked += n;
}

/* Is a lookup in ci, which is behind the rows, still cheaper than putting
 * it right? Few rows to look at besides, and not for the thousandth time. */
static bool view_pays(const Table *t, ColIndex *ci) {
    const size_t behind = colidx_behind(t, ci);
    if (ci->nrows <= COLIDX_EAGER || behind + ci->ngone > 1024 + ci->nrows / 1024) return false;
    return colidx_looked_at(ci, behind + 1) <= ci->nrows / 2;
}

/* ci put right (with other threads about: a new node, as build_node). */
static ColIndex *refreshed(Table *t, ColIndex *ci, const TableKey *k) {
    if (colidx_behind(t, ci) > ci->nrows / 2 + 64) return build_node(t, ci, k);
    if (!rows_threaded) {
        colidx_refresh(t, k, ci, ci);
        return ci;
    }
    ColIndex *n = node_for(k);
    n->built = true;
    colidx_refresh(t, k, ci, n);
    n->next = t->colidx;
    __atomic_store_n(&t->colidx, n, __ATOMIC_RELEASE);
    return n;
}

/* Builds index k if that is worth it, else notes that it was
 * wanted: at once for a small table, else for the second lookup if nothing
 * changed in between or it was never built (few changes keep it valid), or
 * for the 16th since a change that did not. (A sort costs as much as some
 * 30 scans.) */
static ColIndex *make_index(Table *t, const TableKey *k) {
    ColIndex *ci = first_node(t, k);
    if (!ci) ci = new_node(t, k);
    const bool again = ci->wanted_at == t->version;
    ci->wanted_at = t->version;
    const int wants = ci->wants + 1;
    __atomic_store_n(&ci->wants, wants, __ATOMIC_RELAXED); /* (colidx_clone may read it now) */
    if (t->rows.len > COLIDX_EAGER && !again && wants < (ci->built ? 16 : 2)) return NULL;
    __atomic_store_n(&ci->wants, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&ci->built, true, __ATOMIC_RELAXED);
    return build_node(t, ci, k);
}

ColIndex *colidx_usable(Table *t, const TableKey *k, bool view) {
    const size_t min = t->auto_index ? 16 : COLIDX_MIN_ROWS;
    if (!k || k->cols[0] < 0 || t->rows.len < min || t->rows.len > UINT32_MAX) return NULL;
    ColIndex *ci = first_node(t, k);
    if (valid(t, ci) && (colidx_current(t, ci) || (view && view_pays(t, ci)))) return ci;
    /* made or built by one thread at a time (several may read a committed
     * table; its indexes are never changed once built) */
    CacheSet *cs = rows_threaded ? cacheset_share(t) : NULL;
    if (cs) cache_build_lock(cs);
    ci = first_node(t, k);
    if (!valid(t, ci)) ci = make_index(t, k);
    else if (!colidx_current(t, ci)) ci = refreshed(t, ci, k);
    if (cs) cache_build_unlock(cs);
    cacheset_release(cs);
    return ci;
}

void colidx_put(Table *t, const TableKey *k, ColIndex *ci) {
    ci->col = k->cols[0];
    ci->nkey = k->n;
    ci->key = xmalloc(sizeof(int) * (size_t)k->n);
    memcpy(ci->key, k->cols, sizeof(int) * (size_t)k->n);
    ci->built = true;
    ci->version = t->version;
    ci->next = t->colidx;
    __atomic_store_n(&t->colidx, ci, __ATOMIC_RELEASE);
}

const ColIndex *colidx_built(const Table *t, const TableKey *k) {
    const ColIndex *ci = k->n > 0 && k->cols[0] >= 0 ? first_node(t, k) : NULL;
    return valid(t, ci) && colidx_current(t, ci) ? ci : NULL;
}

void colidx_make(Table *t, const TableKey *k) {
    if (!colidx_usable(t, k, false)) colidx_usable(t, k, false); /* the second want builds it */
}

void colidx_build_now(Table *t, int col) { colidx_make(t, colidx_key_for(t, col)); }

const int *colidx_key_of(const Table *t, const TableKey *k, int *n) {
    const ColIndex *ci = k ? first_node(t, k) : NULL;
    if (!valid(t, ci)) return NULL;
    *n = ci->nkey;
    return ci->key;
}

const int *colidx_key(const Table *t, int col, int *n) { return colidx_key_of(t, colidx_key_for(t, col), n); }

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
