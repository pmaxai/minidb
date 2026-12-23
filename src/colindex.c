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

static _Thread_local const Table *sort_rows; /* for cmp_pos */
static _Thread_local int sort_from;

/* Positions of rows equal in the key columns before sort_from, in index order. */
static int cmp_pos(const void *a, const void *b) {
    const Row *x = sort_rows->rows.items[*(const uint32_t *)a], *y = sort_rows->rows.items[*(const uint32_t *)b];
    for (int j = sort_from; j < sort_key->n; j++) {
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
 * a lock (also one that is behind the rows, view_pays, and
 * table_clone), so a new node is built and put in front; the old ones go
 * with the table. */
static ColIndex *build_node(Table *t, ColIndex *ci, int col, const TableKey *k) {
    if (!rows_threaded) {
        build(t, ci, k);
        return ci;
    }
    ColIndex *n = xcalloc(1, sizeof *n);
    n->col = col;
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
        bool seen = false; /* (only the first node of a column counts) */
        for (const ColIndex *x = c->colidx; x && !seen; x = x->next) seen = x->col == ci->col;
        if (seen) continue;
        ColIndex *n = xcalloc(1, sizeof *n);
        n->col = ci->col;
        n->wants = __atomic_load_n(&ci->wants, __ATOMIC_RELAXED);
        n->built = __atomic_load_n(&ci->built, __ATOMIC_RELAXED);
        *tail = n;
        tail = &n->next;
        if (!ci->pos || __atomic_load_n(&ci->version, __ATOMIC_ACQUIRE) != t->version || colidx_old(ci) > t->rows.len) {
            n->version = UINT64_MAX;
            continue;
        }
        n->key = xmalloc(sizeof(int) * (size_t)ci->nkey);
        memcpy(n->key, ci->key, sizeof(int) * (size_t)ci->nkey);
        n->nkey = ci->nkey;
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

static void build(Table *t, ColIndex *ci, const TableKey *k) {
    if (t->uid && t->rows.len >= LARGE_TABLE_ROWS && colidx_of(t, k->cols[0]) == k) made = true;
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
    if (!ci->key || !same_cols(ci, k)) { /* (else a scan may still hold it: Scan.ix_key) */
        free(ci->key);
        ci->key = xmalloc(sizeof(int) * (size_t)k->n);
        memcpy(ci->key, k->cols, sizeof(int) * (size_t)k->n);
        ci->nkey = k->n;
    }
    ci->nrows = n;
    __atomic_store_n(&ci->version, t->version, __ATOMIC_RELEASE);
}

static ColIndex *first_node(const Table *t, int col) {
    ColIndex *ci = __atomic_load_n(&t->colidx, __ATOMIC_ACQUIRE);
    while (ci && ci->col != col) ci = ci->next;
    return ci;
}

/* Does ci hold the rows of t, with what it notes (colindex_int.h)? */
static bool valid(const Table *t, const ColIndex *ci, const TableKey *k) {
    return ci && __atomic_load_n(&ci->version, __ATOMIC_ACQUIRE) == t->version && ci->pos && colidx_old(ci) <= t->rows.len &&
           same_cols(ci, k);
}

static ColIndex *fresh_index(const Table *t, int col, const TableKey *k) {
    ColIndex *ci = first_node(t, col);
    return valid(t, ci, k) && colidx_current(t, ci) ? ci : NULL;
}

/* n more rows looked at because ci is behind; all of them so far. */
static size_t looked_at(ColIndex *ci, size_t n) {
    if (rows_threaded) return __atomic_add_fetch(&ci->looked, n, __ATOMIC_RELAXED);
    return ci->looked += n;
}

/* Is a lookup in ci, which is behind the rows, still cheaper than putting
 * it right? Few rows to look at besides, and not for the thousandth time. */
static bool view_pays(const Table *t, ColIndex *ci) {
    const size_t behind = colidx_behind(t, ci);
    if (ci->nrows <= COLIDX_EAGER || behind + ci->ngone > 1024 + ci->nrows / 1024) return false;
    return looked_at(ci, behind + 1) <= ci->nrows / 2;
}

/* ci put right (with other threads about: a new node, as build_node). */
static ColIndex *refreshed(Table *t, ColIndex *ci, const TableKey *k) {
    if (colidx_behind(t, ci) > ci->nrows / 2 + 64) return build_node(t, ci, ci->col, k);
    if (!rows_threaded) {
        colidx_refresh(t, k, ci, ci);
        return ci;
    }
    ColIndex *n = xcalloc(1, sizeof *n);
    n->col = ci->col;
    n->built = true;
    n->key = xmalloc(sizeof(int) * (size_t)ci->nkey);
    memcpy(n->key, ci->key, sizeof(int) * (size_t)ci->nkey);
    n->nkey = ci->nkey;
    colidx_refresh(t, k, ci, n);
    n->next = t->colidx;
    __atomic_store_n(&t->colidx, n, __ATOMIC_RELEASE);
    return n;
}

/* Builds the index of col if that is worth it, else notes that it was
 * wanted: at once for a small table, else for the second lookup if nothing
 * changed in between or it was never built (few changes keep it valid), or
 * for the 16th since a change that did not. (A sort costs as much as some
 * 30 scans.) */
static ColIndex *make_index(Table *t, int col, const TableKey *k) {
    ColIndex *ci = first_node(t, col);
    if (!ci) ci = new_node(t, col);
    const bool again = ci->wanted_at == t->version;
    ci->wanted_at = t->version;
    const int wants = ci->wants + 1;
    __atomic_store_n(&ci->wants, wants, __ATOMIC_RELAXED); /* (colidx_clone may read it now) */
    if (t->rows.len > COLIDX_EAGER && !again && wants < (ci->built ? 16 : 2)) return NULL;
    __atomic_store_n(&ci->wants, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&ci->built, true, __ATOMIC_RELAXED);
    return build_node(t, ci, col, k);
}

/* The valid index of col, built now if it was wanted before at this
 * version; NULL if a scan should be used this time. view: it may be behind
 * the rows (the caller looks at the notes, too). */
static ColIndex *usable(Table *t, int col, bool view) {
    size_t min = t->auto_index ? 16 : COLIDX_MIN_ROWS;
    if (t->rows.len < min || t->rows.len > UINT32_MAX || col < 0 || col >= t->ncols) return NULL;
    const TableKey *k = key_for(t, col);
    if (!k) return NULL;
    ColIndex *ci = first_node(t, col);
    if (valid(t, ci, k) && (colidx_current(t, ci) || (view && view_pays(t, ci)))) return ci;
    /* made or built by one thread at a time (several may read a committed
     * table; its indexes are never changed once built) */
    CacheSet *cs = rows_threaded ? cacheset_share(t) : NULL;
    if (cs) cache_build_lock(cs);
    ci = first_node(t, col);
    if (!valid(t, ci, k)) ci = make_index(t, col, k);
    else if (!colidx_current(t, ci)) ci = refreshed(t, ci, k);
    if (cs) cache_build_unlock(cs);
    cacheset_release(cs);
    return ci;
}

const ColIndex *colidx_built(const Table *t, const TableKey *k) {
    int col = k->n > 0 ? k->cols[0] : -1;
    return col >= 0 && key_for(t, col) == k ? fresh_index(t, col, k) : NULL;
}

void colidx_build_now(Table *t, int col) {
    if (!usable(t, col, false)) usable(t, col, false); /* the second want builds it */
}

/* The row of entry i; NULL if it was deleted or has another key now. */
static const Row *entry_row(const Table *t, const ColIndex *ci, size_t i, uint32_t *now) {
    const uint32_t p = ci->pos[i];
    if (colidx_in(ci->redo, ci->nredo, p)) return NULL;
    const size_t g = ci->ngone ? colidx_rank(ci->gone, ci->ngone, p) : 0;
    if (g < ci->ngone && ci->gone[g] == p) return NULL;
    *now = p - (uint32_t)g;
    return t->rows.items[*now];
}

/* First entry whose value is >= key (or > key when after). */
static size_t bound(const Table *t, const ColIndex *ci, Value key, bool after) {
    size_t lo = 0, hi = ci->nrows;
    uint64_t kp = colidx_prefix(key);
    const bool whole = key_whole(ci, key, kp);
    while (lo < hi) {
        const size_t mid = lo + (hi - lo) / 2;
        size_t m = mid; /* the entry that decides: mid, or the next one with its prefix that has a row */
        uint64_t p = ci->pfx[mid];
        int c = p != kp ? (p < kp ? -1 : 1) : 0;
        if (!c && !whole) {
            uint32_t now;
            const Row *r = NULL;
            while (m < hi && ci->pfx[m] == kp && !(r = entry_row(t, ci, m, &now))) m++;
            c = r ? value_compare(r->vals[ci->col], key) : 1;
        }
        if (c < 0 || (after && c == 0)) lo = m + 1;
        else hi = mid;
    }
    return lo;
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

/* What a lookup is for: values from lo to hi (NULL: no bound; the same
 * pointer: equal to it). */
typedef struct {
    const Value *lo, *hi;
    bool lo_strict, hi_strict;
} Bounds;

static bool in_bounds(const Bounds *b, Value v) {
    if (b->lo) {
        const int c = value_compare(v, *b->lo);
        if (b->lo == b->hi) return c == 0;
        if (c < 0 || (c == 0 && b->lo_strict)) return false;
    }
    if (!b->hi) return true;
    const int c = value_compare(v, *b->hi);
    return c < 0 || (c == 0 && !b->hi_strict);
}

/* The rows in bounds that ci's arrays lack: *n positions; *last: they come
 * after all others in rowid order. */
static uint32_t *came_since(const Table *t, const ColIndex *ci, const Bounds *b, Arena *a, size_t *n, bool *last) {
    const uint64_t plo = b->lo ? colidx_prefix(*b->lo) : 0, phi = b->hi ? colidx_prefix(*b->hi) : UINT64_MAX;
    const size_t behind = colidx_behind(t, ci), old = colidx_old(ci);
    uint32_t *came = NULL;
    *n = 0;
    *last = true;
    for (size_t i = 0, g = 0; i < behind; i++) {
        size_t r = old + i - ci->nredo;
        if (i < ci->nredo) {
            while (g < ci->ngone && ci->gone[g] < ci->redo[i]) g++;
            if (g < ci->ngone && ci->gone[g] == ci->redo[i]) continue; /* (deleted later) */
            r = ci->redo[i] - g;
        }
        const Value v = t->rows.items[r]->vals[ci->col];
        const uint64_t p = colidx_prefix(v);
        if (p < plo || p > phi || !in_bounds(b, v)) continue;
        if (!came) came = arena_alloc_raw(a, sizeof *came * behind);
        came[(*n)++] = (uint32_t)r;
        *last = *last && i >= ci->nredo;
    }
    return came;
}

/* The entries [from, to) of ci, which is behind, as they are now: without
 * the rows that left, with those that came. */
static void view(const Table *t, ColIndex *ci, const TableKey *k, size_t from, size_t to, const Bounds *b, Arena *a,
                 const uint32_t **pos, size_t *n) {
    size_t m, have = 0;
    bool last;
    uint32_t *came = came_since(t, ci, b, a, &m, &last);
    const bool as_is = !ci->ngone && !ci->nredo; /* (rows were only appended) */
    if (!m && as_is) {
        if (!rows_threaded) ci->used = statement;
        *pos = ci->pos + from;
        *n = to - from;
        return;
    }
    uint32_t *all = arena_alloc_raw(a, sizeof *all * (to - from + m + 1));
    if (as_is) {
        have = to - from;
        memcpy(all, ci->pos + from, sizeof *all * have);
    } else {
        for (size_t i = from; i < to; i++) have += entry_row(t, ci, i, &all[have]) != NULL;
    }
    looked_at(ci, to - from);
    *pos = all;
    *n = have + m;
    if (!m) return;
    const bool equal = b->lo && b->lo == b->hi;
    if (last && equal && ci->nkey == 1) {
        memcpy(all + have, came, sizeof *all * m);
        return;
    }
    colidx_sort_by(k, false, false);
    sort_rows = t;
    sort_from = equal ? 1 : 0;
    qsort(came, m, sizeof *came, cmp_pos);
    for (size_t o = have + m; m > 0;) { /* merged from the end */
        if (have && cmp_pos(&all[have - 1], &came[m - 1]) > 0) all[--o] = all[--have];
        else all[--o] = came[--m];
    }
}

/* The entries [from, to) of ci, the usable index of col, for a lookup of b.
 * False: too many for a view, ci is another index now (put right). */
static bool take(Table *t, int col, ColIndex **ci, size_t from, size_t to, const Bounds *b, Arena *a, const uint32_t **pos,
                 size_t *n) {
    ColIndex *x = *ci;
    if (to < from) to = from;
    if (!colidx_current(t, x)) {
        if (to - from > x->nrows / 16) {
            *ci = usable(t, col, false);
            return false;
        }
        view(t, x, key_for(t, col), from, to, b, a, pos, n);
        return true;
    }
    if (!rows_threaded) x->used = statement;
    *pos = x->pos + from;
    *n = to - from;
    return true;
}

bool colidx_equal(Table *t, int col, Value key, Arena *a, const uint32_t **pos, size_t *n) {
    const Bounds b = {&key, &key, false, false};
    const uint64_t kp = colidx_prefix(key);
    for (ColIndex *ci = usable(t, col, true); ci;) {
        const size_t lo = bound(t, ci, key, false);
        size_t hi = lo;
        if (key_whole(ci, key, kp)) hi = prefix_end(ci, lo, kp);
        else {
            uint32_t now;
            for (const Row *r; hi < ci->nrows && ci->pfx[hi] == kp; hi++) {
                if ((r = entry_row(t, ci, hi, &now)) && value_compare(r->vals[ci->col], key) != 0) break;
            }
        }
        if (take(t, col, &ci, lo, hi, &b, a, pos, n)) return true;
    }
    return false;
}

bool colidx_range(Table *t, int col, const Value *lo, bool lo_strict, const Value *hi, bool hi_strict, Arena *a,
                  const uint32_t **pos, size_t *n) {
    const Bounds b = {lo, hi, lo_strict, hi_strict};
    for (ColIndex *ci = usable(t, col, lo || hi); ci;) {
        *pos = ci->pos;
        *n = 0;
        if ((lo && lo->type == VT_NULL) || (hi && hi->type == VT_NULL)) return true;
        const size_t from = lo ? bound(t, ci, *lo, lo_strict) : 0, to = hi ? bound(t, ci, *hi, !hi_strict) : ci->nrows;
        if (take(t, col, &ci, from, to, &b, a, pos, n)) return true;
    }
    return false;
}

size_t colidx_first_keys(const Table *t, int col, bool back, size_t keys, size_t most) {
    const TableKey *key = key_for(t, col);
    const ColIndex *ci = key ? fresh_index(t, col, key) : NULL;
    if (!ci || keys > 4096) return SIZE_MAX;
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
