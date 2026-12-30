/* Column copies made, kept up to date and handed out: see colcache.h. */
#include "colcache_int.h"
#include "colset.h"
#include "bigmem.h"
#include "lookupfill.h"
#include "rowslots.h"
#include "threads.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "methods.h"
#include "util.h"

bool colcache_on(void) {
    static _Thread_local int on = -1;
    if (on < 0) on = strcmp(default_method("filter_scan"), "rows") != 0;
    return on == 1;
}

/* The arrays with an entry per row: X(name). */
#define ROW_ARRAYS(X) X(kind) X(iv) X(i8) X(i16) X(rows)

static void cc_resize(ColCache *c, size_t n) {
    if (n <= c->cap) return;
    size_t cap = n + n / 4 + 16, ob = cc_nblocks(c->cap), nb = cc_nblocks(cap), had = c->cap;
#define GROW(a) \
    if (c->gap) memmove(c->a - c->gap, c->a, sizeof *c->a * c->n); \
    c->a = mem_realloc(c->a ? c->a - c->gap : NULL, sizeof *c->a * cap);
    ROW_ARRAYS(GROW)
    if (c->has_texts) {
        GROW(i2)
        GROW(th)
    }
#undef GROW
    if (c->gap) had = c->n, c->gap = 0;
    for (size_t i = had; i < cap; i++) c->rows[i] = NULL;
    c->bver = mem_realloc(c->bver, sizeof(uint64_t) * (nb + 1));
    c->bnonint = mem_realloc(c->bnonint, sizeof(uint32_t) * (nb + 1));
    c->bsmall = mem_realloc(c->bsmall, nb + 1);
    c->bmed = mem_realloc(c->bmed, nb + 1);
    for (size_t b = ob; b <= nb; b++) c->bver[b] = UINT64_MAX, c->bsmall[b] = 0, c->bmed[b] = 0;
    c->cap = cap;
}

/* Matches the table's length: positions past it let go of their rows,
 * the blocks around the old and new ends are read again. */
static void cc_len(ColCache *c, const Table *t) {
    size_t n = t->rows.len;
    if (n == c->n) return;
    cc_resize(c, n);
    for (size_t i = n; i < c->n; i++) {
        if (c->rows[i]) row_unref(c->rows[i]);
        c->rows[i] = NULL;
    }
    size_t from = (n < c->n ? n : c->n) / CC_B, to = cc_nblocks(n > c->n ? n : c->n);
    for (size_t b = from; b < to; b++) c->bver[b] = UINT64_MAX;
    c->n = n;
}

/* (own: this thread's, for a copy of computed values that several threads fill) */
void cc_read(ColCache *c, size_t i, Row *r, ComputedRun *own) {
    row_ref(r);
    if (c->rows[i]) row_unref(c->rows[i]);
    c->rows[i] = r;
    Value v = r->vals[0];
    const bool known = !c->of || computed_value(c->of, own, r, &v);
    if (!c->of) v = r->vals[c->col];
    if (!known) {
        c->kind[i] = CC_UNKNOWN;
        c->iv[i] = 0;
    } else if (v.type == VT_NULL) {
        c->kind[i] = 0;
        c->iv[i] = 0;
    } else if (v.type == VT_INT) {
        c->kind[i] = 1;
        c->iv[i] = v.u.i;
        c->i8[i] = v.u.i >= -128 && v.u.i <= 127 ? (int8_t)v.u.i : 0;
        c->i16[i] = v.u.i >= INT16_MIN && v.u.i <= INT16_MAX ? (int16_t)v.u.i : 0;
        return;
    } else if (v.type == VT_REAL) {
        c->kind[i] = 2;
        memcpy(&c->iv[i], &v.u.r, sizeof(double));
    } else if (v.type == VT_TEXT) {
        c->kind[i] = 4;
        const TextKey k = text_key(v.u.s, v.n);
        c->iv[i] = (int64_t)k.a;
        if (c->i2) c->i2[i] = (int64_t)k.b, c->th[i] = k.h;
        if (!k.one) __atomic_store_n(&c->long_text, true, __ATOMIC_RELAXED); /* (several threads fill) */
        if (!k.whole) __atomic_store_n(k.b & 0xff ? &c->long_key : &c->nul_key, true, __ATOMIC_RELAXED);
    } else {
        c->kind[i] = 3;
        c->iv[i] = 0;
    }
    c->i8[i] = 0;
    c->i16[i] = 0;
}

/* Block b's summaries hold for its rows lo … hi − 1, too, from now on. */
static void cc_join(ColCache *c, size_t b, size_t lo, size_t hi) {
    uint32_t nonint = 0, big = 0, huge = 0;
    for (size_t i = lo; i < hi; i++) {
        nonint += c->kind[i] != 1;
        big += (uint64_t)c->iv[i] + 128 > 255; /* (reals' bits: counted, the block has nonint anyway) */
        huge += (uint64_t)c->iv[i] + 32768 > 65535;
    }
    c->bnonint[b] |= nonint != 0;
    c->bsmall[b] &= nonint == 0 && big == 0;
    c->bmed[b] &= nonint == 0 && huge == 0;
}

/* Block b's summaries once its rows are read. */
void cc_block_done(ColCache *c, const Table *t, size_t b) {
    const size_t lo = b * CC_B, hi = lo + CC_B < c->n ? lo + CC_B : c->n;
    c->bnonint[b] = 0;
    c->bsmall[b] = c->bmed[b] = 1;
    cc_join(c, b, lo, hi);
    __atomic_store_n(&c->bver[b], t->version, __ATOMIC_RELEASE);
}

/* Block b up to date: rows whose Row pointer changed are read again, and
 * the block's summaries made again if any was (a write elsewhere in the
 * table changes the version, not these rows). (Build lock held, by this
 * thread or the one that started it.) */
static void cc_block_read(ColCache *c, const Table *t, size_t b, ComputedRun *own) {
    if (c->bver[b] == t->version) return;
    const bool redo = c->bver[b] == UINT64_MAX;
    if (!redo && table_grown_since(t, c->bver[b])) { /* (a block the end was in is marked by cc_len) */
        __atomic_store_n(&c->bver[b], t->version, __ATOMIC_RELEASE);
        return;
    }
    size_t lo = b * CC_B, hi = lo + CC_B < c->n ? lo + CC_B : c->n;
    Row *const *items = t->rows.items;
    uint16_t changed[CC_B];
    size_t nc = 0;
    const bool same = hi <= lo || memcmp(c->rows + lo, items + lo, sizeof *items * (hi - lo)) == 0; /* (mostly) */
    for (size_t i = lo; i < hi && !same; i++) {
        if (c->rows[i] != items[i]) changed[nc++] = (uint16_t)(i - lo);
    }
    for (size_t x = 0; x < nc; x++) {
        if (x + 16 < nc) __builtin_prefetch(items[lo + changed[x + 16]]);
        cc_read(c, lo + changed[x], items[lo + changed[x]], own);
    }
    if (nc || redo) cc_block_done(c, t, b);
    else __atomic_store_n(&c->bver[b], t->version, __ATOMIC_RELEASE);
}

void cc_block(ColCache *c, const Table *t, size_t b) {
    if (__atomic_load_n(&c->bver[b], __ATOMIC_ACQUIRE) == t->version) return;
    cache_build_lock(c->cs);
    cc_block_read(c, t, b, NULL);
    cache_build_unlock(c->cs);
}

/* The copies gone[0 … n) (ascending) leave; the fewer of those before and
 * after them move, those after them have lower positions. Fewer than a block: a block's rows come from it and the next one, and
 * its summaries hold for all of them; else they are made again. */
static void cc_take_out(ColCache *c, const uint32_t *gone, size_t n) {
    if (!n) return;
    for (size_t k = 0; k < n; k++) row_unref(c->rows[gone[k]]);
    const size_t to = c->n - n;
    if (gone[n - 1] < to - gone[0]) {
#define UP(a) \
    for (size_t k = n, end = (size_t)gone[n - 1] + 1; k-- > 0;) { \
        const size_t lo = k ? (size_t)gone[k - 1] + 1 : 0, m = gone[k] - lo; \
        end -= m; \
        memmove(c->a + end, c->a + lo, sizeof *c->a * m); \
    } \
    c->a += n;
        ROW_ARRAYS(UP)
        if (c->i2) {
            UP(i2)
            UP(th)
        }
#undef UP
        c->gap += n;
        c->cap -= n;
    } else {
#define DOWN(a) \
    for (size_t k = 0, at = gone[0]; k < n; k++) { \
        const size_t lo = (size_t)gone[k] + 1, m = (k + 1 < n ? gone[k + 1] : c->n) - lo; \
        memmove(c->a + at, c->a + lo, sizeof *c->a * m); \
        at += m; \
    }
        ROW_ARRAYS(DOWN)
        if (c->i2) {
            DOWN(i2)
            DOWN(th)
        }
#undef DOWN
        for (size_t k = to; k < c->n; k++) c->rows[k] = NULL; /* (moved, with their references) */
    }
    const size_t nb = cc_nblocks(c->n);
    c->n = to;
    for (size_t b = gone[0] / CC_B; b < nb; b++) {
        const bool two = b + 1 < nb;
        if (n >= CC_B || b >= cc_nblocks(to) || (two && c->bver[b + 1] == UINT64_MAX)) c->bver[b] = UINT64_MAX;
        if (!two || c->bver[b] == UINT64_MAX) continue;
        const size_t hi = (b + 1) * CC_B < to ? (b + 1) * CC_B : to; /* the last n of them, or fewer, are new here */
        cc_join(c, b, hi - b * CC_B > n ? hi - n : b * CC_B, hi);
    }
}

/* Every block that was read is as the table is now. */
static void cc_blocks_at(ColCache *c, uint64_t version) {
    for (size_t b = 0; b < cc_nblocks(c->n); b++) {
        if (c->bver[b] != UINT64_MAX) c->bver[b] = version;
    }
}

/* The rows changed since c was up to date are read again, those deleted
 * leave, by the table's notes of them (rownotes.h); false if they do not
 * tell. (Build lock held.) */
static bool cc_follow(ColCache *c, const Table *t) {
    uint64_t v = c->aligned, last = v; /* the oldest version of a block */
    if (!notes_know(t, v)) return false;
    for (size_t b = 0; b < cc_nblocks(c->n); b++) {
        const uint64_t bv = c->bver[b];
        if (bv == UINT64_MAX || bv == last) continue;
        if (!notes_know(t, bv)) return false;
        last = bv;
        if (bv < v) v = bv;
    }
    const RowSlots had = {.row = c->rows, .n = c->n, .live = c->n};
    RowDiff d = {0};
    const bool ok = slots_diff_noted(&had, t, v, &d);
    if (ok) {
        cc_take_out(c, d.gone.items, d.gone.len);
        cc_blocks_at(c, t->version);
        for (size_t k = 0; k < d.pos.len; k++) {
            const size_t i = d.pos.items[k], b = i / CC_B;
            if (c->bver[b] == UINT64_MAX) continue; /* (read when it is wanted) */
            cc_read(c, i, t->rows.items[i], NULL);
            if (k + 1 == d.pos.len || d.pos.items[k + 1] / CC_B != b) cc_block_done(c, t, b);
        }
#ifdef __SANITIZE_ADDRESS__
        for (size_t i = 0; i < c->n; i++) {
            if (c->bver[i / CC_B] == UINT64_MAX || c->rows[i] == t->rows.items[i]) continue;
            fprintf(stderr, "rownotes: %s: the copy of column %d has another row at %zu\n", t->name, c->col, i);
            abort();
        }
#endif
    }
    rowdiff_free(&d);
    return ok;
}

/* The same by comparing all rows (as slots_diff; blocks not read yet have
 * none): the copies of rows deleted since they were read leave; what
 * changed else is found by the blocks' Row pointer checks. Gives up on
 * rows put in between, or many changes. (Build lock held.) */
static void cc_close_gaps(ColCache *c, const Table *t) {
    enum { RUN = 512 };
    Row *const *now = t->rows.items;
    const size_t n = t->rows.len, most = c->n / 8 + 16;
    VEC(uint32_t) gone = {0};
    size_t i = 0, x = 0;
    bool ok = true, exact = true; /* exact: every other copy is of the row now at its new position */
    while (x < c->n && ok) {
        size_t m = c->n - x < n - i ? c->n - x : n - i;
        if (m > RUN) m = RUN;
        if (m && memcmp(c->rows + x, now + i, sizeof *now * m) == 0) {
            x += m, i += m;
            continue;
        }
        while (m && c->rows[x] == now[i]) x++, i++, m--;
        if (x == c->n) break;
        const Row *r = c->rows[x];
        if (!r || gone.len >= most || (i < n && r->rowid > now[i]->rowid)) {
            ok = false; /* (not read, many gone, or a row put in between) */
        } else if (i < n && r->rowid == now[i]->rowid) {
            x++, i++; /* (the same row changed: read again by its block) */
            exact = false;
        } else {
            vec_push(&gone, (uint32_t)x++);
        }
    }
    if (ok) cc_take_out(c, gone.items, gone.len);
    cc_blocks_at(c, ok && exact ? t->version : 0); /* (0: Row pointers are checked, the summaries kept) */
    vec_free(&gone);
}

ColCache *cc_find(CacheSet *cs, int col) {
    ColCache *c = cs->colcache;
    while (c && c->col != col) c = c->next;
    return c;
}

ColCache *cc_new(CacheSet *cs, const Table *t, int col) {
    ColCache *c = xcalloc(1, sizeof *c);
    c->cs = cs;
    c->col = col;
    c->has_texts = col >= t->ncols || t->cols[col].aff == AFF_TEXT || t->cols[col].aff == AFF_NONE;
    c->next = cs->colcache;
    cs->colcache = c;
    return c;
}

ColCache *cc_get(Table *t, int col) {
    if (col < 0 || (col >= t->ncols && col < COMPUTED) || t->rows.len >= CC_UNDECIDED) return NULL;
    CacheSet *cs = cache_use(t);
    if (!cs) return NULL;
    cache_build_lock(cs);
    ColCache *c = cc_find(cs, col);
    if (!c && col >= COMPUTED) { /* (gone since) */
        cache_build_unlock(cs);
        return NULL;
    }
    if (!c) c = cc_new(cs, t, col);
    if (c->n && c->aligned != t->version && !table_grown_since(t, c->aligned) && !cc_follow(c, t)) cc_close_gaps(c, t);
    c->aligned = t->version;
    cc_len(c, t);
    cache_build_unlock(cs);
    return c;
}

bool colcache_view(Table *t, int col, ColView *v) {
    ColCache *c = cc_get(t, col);
    if (!c) return false;
    if (c->of) cc_first_fill(c, t);
    for (size_t b = 0; b < cc_nblocks(c->n); b++) cc_block(c, t, b);
    *v = (ColView){c->kind, c->iv, c->n};
    return true;
}

void colcache_kinds(const ColView *v, const uint32_t *ix, size_t lo, size_t m, size_t count[5]) {
    memset(count, 0, sizeof *count * 5);
    for (size_t x = 0; x < m && ix; x++) {
        const uint8_t is = v->kind[ix[lo + x]];
        for (int k = 0; k < 5; k++) count[k] += is == k;
    }
    for (size_t at = 0; at < m && !ix; at += 128) { /* (sums of bytes: SIMD) */
        const uint8_t *is = v->kind + lo + at;
        const size_t n = m - at < 128 ? m - at : 128;
        uint8_t c0 = 0, c1 = 0, c2 = 0, c4 = 0;
        for (size_t x = 0; x < n; x++) c0 += is[x] == 0, c1 += is[x] == 1, c2 += is[x] == 2, c4 += is[x] == 4;
        count[0] += c0, count[1] += c1, count[2] += c2, count[4] += c4;
        count[3] += n - c0 - c1 - c2 - c4;
    }
}

/* The copy of col, if there is one (another session may be putting one into
 * the list: the set's lock is not held here). */
static ColCache *found(const Table *t, int col) {
    CacheSet *cs = cache_use(t);
    if (!cs) return NULL;
    cache_build_lock(cs);
    ColCache *c = cc_find(cs, col);
    cache_build_unlock(cs);
    return c;
}

const int64_t *colcache_told_texts(Table *t, int col) {
    const ColCache *c = found(t, col);
    return c && c->i2 && !__atomic_load_n(&c->long_key, __ATOMIC_RELAXED) && !__atomic_load_n(&c->nul_key, __ATOMIC_RELAXED) ? c->i2 : NULL;
}

bool colcache_short_texts(Table *t, int col) {
    const ColCache *c = found(t, col);
    return c && !__atomic_load_n(&c->long_text, __ATOMIC_RELAXED);
}

bool colcache_view_sorted(Table *t, int col, ColView *v) {
    if (!colcache_view(t, col, v)) return false;
    ColCache *c = found(t, col);
    if (!c) return false; /* (an expression's that another statement put out meanwhile) */
    if (__atomic_load_n(&c->sorted_at, __ATOMIC_ACQUIRE) != t->version + 1) {
        cache_build_lock(c->cs);
        bool ok = true;
        for (size_t b = 0; b < cc_nblocks(c->n) && ok; b++) ok = c->bnonint[b] == 0; /* (a quick no for most columns) */
        for (size_t i = 1; i < c->n && ok; i++) ok = c->iv[i - 1] <= c->iv[i];
        c->sorted = ok;
        __atomic_store_n(&c->sorted_at, t->version + 1, __ATOMIC_RELEASE);
        cache_build_unlock(c->cs);
    }
    return c->sorted;
}

bool colcache_views(Table *t, const int *cols, int n, ColView *out) {
    enum { MAXC = 32 };
    ColCache *cs[MAXC];
    int m = 0; /* distinct caches */
    if (n > MAXC) return false;
    for (int i = 0; i < n; i++) {
        ColCache *c = cc_get(t, cols[i]);
        if (!c) return false;
        bool dup = false;
        for (int k = 0; k < m && !dup; k++) dup = cs[k] == c;
        if (!dup) cs[m++] = c;
    }
    Row *const *items = t->rows.items;
    size_t len = t->rows.len;
    for (int k = 0; k < m; k++) {
        if (cs[k]->of) cc_first_fill(cs[k], t);
    }
    if (m) cache_build_lock(cs[0]->cs);
    for (size_t b = 0; b < cc_nblocks(len); b++) {
        ColCache *need[MAXC];
        int nn = 0;
        for (int k = 0; k < m; k++) {
            if (cs[k]->bver[b] == t->version) continue;
            if (cs[k]->bver[b] != UINT64_MAX && table_grown_since(t, cs[k]->bver[b])) {
                __atomic_store_n(&cs[k]->bver[b], t->version, __ATOMIC_RELEASE);
                continue;
            }
            need[nn++] = cs[k];
        }
        if (!nn) continue;
        size_t lo = b * CC_B, hi = lo + CC_B < len ? lo + CC_B : len;
        bool redo[MAXC], any = false;
        for (int k = 0; k < nn; k++) { /* (a write elsewhere in the table changes no row here) */
            redo[k] = need[k]->bver[b] == UINT64_MAX;
            redo[k] = redo[k] || memcmp(need[k]->rows + lo, items + lo, sizeof *items * (hi - lo)) != 0;
            any |= redo[k];
        }
        for (size_t i = lo; i < hi && any; i++) {
            if (i + 16 < len) { /* the row 16 ahead: its header and first values */
                __builtin_prefetch(items[i + 16]);
                __builtin_prefetch((const char *)items[i + 16] + 64);
            }
            Row *r = items[i];
            for (int k = 0; k < nn; k++) {
                if (need[k]->rows[i] != r) cc_read(need[k], i, r, NULL);
            }
        }
        for (int k = 0; k < nn; k++) {
            if (redo[k]) cc_block_done(need[k], t, b);
            else __atomic_store_n(&need[k]->bver[b], t->version, __ATOMIC_RELEASE);
        }
    }
    if (m) cache_build_unlock(cs[0]->cs);
    for (int i = 0; i < n; i++) {
        const ColCache *c = NULL;
        for (int k = 0; k < m; k++) {
            if (cs[k]->col == cols[i]) c = cs[k];
        }
        out[i] = (ColView){c->kind, c->iv, c->n};
    }
    return true;
}

bool cc_pays(uint64_t *want, size_t *want_rows, const Table *t, size_t rows) {
    const bool again = *want == t->version + 1;
    *want = t->version + 1;
    *want_rows = (again ? *want_rows : 0) + rows;
    return again && *want_rows >= t->rows.len / 8;
}

static bool view_fresh(CacheSet *cs, const Table *t, int col, ColView *v) {
    const ColCache *c = cc_find(cs, col);
    if (!c || c->n != t->rows.len) return false;
    for (size_t b = 0; b < cc_nblocks(c->n); b++) {
        if (c->bver[b] != t->version) return false;
    }
    *v = (ColView){c->kind, c->iv, c->n};
    return true;
}

bool colcache_view_fresh(Table *t, int col, ColView *v) {
    if (col < 0 || (col >= t->ncols && col < COMPUTED) || t->rows.len >= CC_UNDECIDED) return false;
    CacheSet *cs = cache_use(t);
    if (!cs) return false;
    cache_build_lock(cs);
    const bool ok = view_fresh(cs, t, col, v);
    cache_build_unlock(cs);
    return ok;
}

/* Does c only have to read the rows that changed since, by the table's
 * notes, and a few blocks (such as the one that rows were added to)? */
static bool follows(ColCache *c, Table *t, size_t rows) {
    if (!notes_know(t, c->aligned) || !cc_get(t, c->col)) return false;
    size_t old = 0;
    for (size_t b = 0; b < cc_nblocks(c->n); b++) old += c->bver[b] != t->version;
    return old <= 2 + rows / CC_B;
}

static bool is_cheap(CacheSet *cs, Table *t, int col, size_t rows) {
    ColCache *c = cc_find(cs, col);
    if (!c && col >= COMPUTED) return false;
    if (c && c->n && follows(c, t, rows)) return true;
    if (!c) c = cc_new(cs, t, col);
    if ((c->n || c->of) && rows * 2 >= t->rows.len) return true; /* (most rows are about to be read; a column's first copy waits for a second query) */
    return cc_pays(&c->want, &c->want_rows, t, rows);
}

bool colcache_view_cheap(Table *t, int col, size_t rows, ColView *v) {
    if (col < 0 || (col >= t->ncols && col < COMPUTED) || t->rows.len >= CC_UNDECIDED) return false;
    CacheSet *cs = cache_use(t);
    if (!cs) return false;
    cache_build_lock(cs);
    const bool fresh = view_fresh(cs, t, col, v), cheap = !fresh && is_cheap(cs, t, col, rows);
    cache_build_unlock(cs);
    return fresh || (cheap && colcache_view(t, col, v));
}

ColCache *colcache_joined(ColCache *c, ColCache *rest) {
    c->next = rest;
    return c;
}

void colcache_free_all(struct ColCache *first) {
    for (ColCache *c = first, *next; c; c = next) {
        next = c->next;
        for (size_t i = 0; i < c->cap; i++) {
            if (c->rows[i]) row_unref(c->rows[i]);
        }
#define FREE(a) mem_free(c->a ? c->a - c->gap : NULL);
        ROW_ARRAYS(FREE)
        FREE(i2)
        FREE(th)
#undef FREE
        mem_free(c->bver);
        mem_free(c->bnonint);
        mem_free(c->bsmall);
        mem_free(c->bmed);
        for (int k = 0; c->memo && k < MEMOS; k++) free(c->memo[k].out), free(c->memo[k].key);
        free(c->memo);
        colset_free(c->set);
        ordcopy_free(c);
        computed_free(c->of);
        free(c);
    }
}

/* A big copy's first fill, block ranges on all cores: reading the rows
 * is bound by memory latency (1M rows: ~30 ms on one core). Only a
 * never-read copy: it holds no rows yet, so the threads only add
 * references, each to rows of its own blocks. */
typedef struct FillJob {
    ColCache *c;
    const Table *t;
    size_t b0, b1;
    const LookupFill *by; /* not NULL: the values are had that way */
} FillJob;

static void *cc_fill_run(void *arg) {
    FillJob *j = arg;
    ComputedRun *own = j->c->of ? computed_run(j->c->of) : NULL;
    for (size_t b = j->b0; b < j->b1; b++) {
        if (j->by) lookup_fill_block(j->by, j->c, j->t, b, own);
        else cc_block_read(j->c, j->t, b, own);
    }
    computed_run_free(own);
    return NULL;
}

void cc_first_fill(ColCache *c, const Table *t) {
    const size_t nb = cc_nblocks(c->n), least = c->of ? 2 : 8; /* blocks per thread */
    int nt = threads_shared_jobs();
    if (!nb || __atomic_load_n(&c->bver[0], __ATOMIC_ACQUIRE) != UINT64_MAX) return; /* (read before) */
    LookupFill by;
    const bool at_once = c->of && lookup_fill_ready(&by, c, t);
    if ((size_t)nt > nb / least) nt = (int)(nb / least);
    if (at_once && nt < 1) nt = 1;
    if (!at_once && (nb < least * 4 - (c->of ? 4 : 0) || nt < 2)) return;
    cache_build_lock(c->cs);
    bool empty = true;
    for (size_t b = 0; b < nb && empty; b++) empty = c->bver[b] == UINT64_MAX;
    if (empty) {
        FillJob *jobs = xmalloc(sizeof *jobs * (size_t)nt);
        for (int k = 0; k < nt; k++) jobs[k] = (FillJob){c, t, nb * (size_t)k / (size_t)nt, nb * (size_t)(k + 1) / (size_t)nt, at_once ? &by : NULL};
        threads_shared(jobs, sizeof *jobs, nt, cc_fill_run);
        free(jobs);
    }
    cache_build_unlock(c->cs);
    if (at_once) lookup_fill_free(&by);
}

/* Blocks b0 … b1 of several never-read copies, each row visited once. */
typedef struct LoadJob {
    ColCache **c;
    int n;
    const Table *t;
    size_t b0, b1;
} LoadJob;

static void *cc_load_run(void *arg) {
    const LoadJob *j = arg;
    Row *const *items = j->t->rows.items;
    for (size_t b = j->b0; b < j->b1; b++) {
        const size_t lo = b * CC_B, hi = lo + CC_B < j->c[0]->n ? lo + CC_B : j->c[0]->n;
        bool fresh = true;
        for (int k = 0; k < j->n; k++) fresh &= j->c[k]->bver[b] == j->t->version;
        if (fresh) continue;
        for (size_t i = lo; i < hi; i++) {
            if (i + 24 < hi) __builtin_prefetch(items[i + 24], 1);
            for (int k = 0; k < j->n; k++) {
                if (j->c[k]->rows[i] != items[i]) cc_read(j->c[k], i, items[i], NULL);
            }
        }
        for (int k = 0; k < j->n; k++) cc_block_done(j->c[k], j->t, b);
    }
    return NULL;
}

void colcache_loaded(Table *t) {
    enum { MAXC = 8 };
    if (!colcache_on() || t->rows.len >= CC_UNDECIDED) return;
    int cols[MAXC], n = 0;
    for (int c = 0; c < t->ncols && n < MAXC; c++) {
        const Affinity a = t->cols[c].aff;
        if (c != t->ipk && t->cols[c].vec_dims <= 0 && (a == AFF_INTEGER || a == AFF_REAL || a == AFF_NUMERIC)) cols[n++] = c;
    }
    ColCache *cs[MAXC];
    for (int k = 0; k < n; k++) {
        if (!(cs[k] = cc_get(t, cols[k]))) return;
    }
    if (!n) return;
    cache_build_lock(cs[0]->cs);
    const size_t nb = cc_nblocks(t->rows.len);
    int nt = threads_shared_jobs();
    if ((size_t)nt > nb) nt = (int)nb;
    if (nt >= 1) {
        LoadJob *jobs = xmalloc(sizeof *jobs * (size_t)nt);
        for (int k = 0; k < nt; k++) jobs[k] = (LoadJob){cs, n, t, nb * (size_t)k / (size_t)nt, nb * (size_t)(k + 1) / (size_t)nt};
        threads_shared(jobs, sizeof *jobs, nt, cc_load_run);
        free(jobs);
    }
    cache_build_unlock(cs[0]->cs);
}

bool colcache_ahead(Table *t, bool (*stop)(void *), void *ud) {
    enum { MAXC = 8, STEP = 2 }; /* blocks between two looks at the input: 8,192 rows, well under a millisecond */
    if (!colcache_on() || t->rows.len >= CC_UNDECIDED) return true;
    int cols[MAXC], n = 0;
    for (int c = 0; c < t->ncols && n < MAXC; c++) {
        const Affinity a = t->cols[c].aff;
        if (c == t->ipk || t->cols[c].vec_dims > 0) continue;
        if (a == AFF_INTEGER || a == AFF_REAL || a == AFF_NUMERIC || a == AFF_TEXT) cols[n++] = c;
    }
    if (!n) return true;
    ColCache *cs[MAXC];
    int have = 0;
    for (int k = 0; k < n; k++) {
        /* (what is there is brought up to date; a new one needs its memory) */
        CacheSet *set = cache_peek(t);
        bool there = false;
        if (set) {
            cache_build_lock(set);
            there = cc_find(set, cols[k]) != NULL;
            cache_build_unlock(set);
        }
        if (!there && mem_full(t->rows.len * 20)) continue;
        ColCache *c = cc_get(t, cols[k]);
        if (c) cs[have++] = c;
    }
    bool done = true;
    const size_t nb = cc_nblocks(t->rows.len);
    for (size_t b = 0; have && b < nb && done; b += STEP) {
        LoadJob j = {cs, have, t, b, b + STEP < nb ? b + STEP : nb};
        cache_build_lock(cs[0]->cs);
        cc_load_run(&j);
        cache_build_unlock(cs[0]->cs);
        done = !(stop && b + STEP < nb && stop(ud));
    }
    cache_end();
    return done;
}
