/* Numeric column copies for filters: see colcache.h. */
#include "colcache.h"
#include "bigmem.h"
#include "cacheset.h"
#include "threads.h"

#include <stdlib.h>
#include <string.h>

#include "eval.h"
#include "methods.h"
#include "util.h"

#if defined(__x86_64__)
#include <immintrin.h>
#define HAVE_X86 1
#endif

/* Blocks of CC_B rows are brought up to date on their own, when a filter
 * first reads them after a change: a scan that stops early (LIMIT) reads
 * only the blocks it reached. */
enum { CC_B = 4096 };

typedef struct ColCache {
    struct ColCache *next;
    CacheSet *cs;      /* whose build lock guards bringing blocks up to date */
    int col;
    size_t n, cap;     /* rows covered (t->rows.len when last matched), allocated */
    uint8_t *kind;     /* 0 NULL, 1 integer, 2 real, 3 other, 4 text */
    int64_t *iv;       /* the integer, or the real's bits */
    Row **rows;        /* the row each position held when read (a reference) */
    uint64_t *bver;    /* per block: Table.version it was read at (UINT64_MAX: never, or
                          its summaries are to be made again: its rows changed) */
    uint32_t *bnonint; /* per block: rows whose kind is not 1 */
    int8_t *i8;        /* the integer when it fits in a byte (else 0) */
    uint8_t *bsmall;   /* per block: every row's integer fits in i8 (and bnonint == 0) */
    int16_t *i16;      /* the integer when it fits in 16 bits (else 0) */
    uint8_t *bmed;     /* per block: every row's integer fits in i16 (and bnonint == 0) */
    uint64_t want;     /* colcache_view_cheap found it stale at Table.version want - 1 (0 = never) */
    size_t want_rows;  /* … wanted for so many rows since */
    uint64_t aligned;  /* Table.version whose deleted rows were taken out (cc_close_gaps) */
    uint64_t sorted_at; /* Table.version + 1 at which sorted was found (0: never) */
    bool sorted;       /* every value an integer, in ascending order (colcache_view_sorted) */
    bool long_text;    /* a text was read whose prefix is not all of it (text_whole); atomic: other sessions
                        * may read other blocks meanwhile, a block's own texts are in before its bver */
    size_t owed;       /* rows tested without the copy (colcache_worth) */
    struct OrdCopy *ord; /* the copy again in the order of column indexes (colcache_view_ordered) */
    int nord;
    struct Memo *memo;   /* answers of colcache_filter whose first term is on this column */
} ColCache;

/* The last answers of colcache_filter: a search that filters the same way
 * again (another query vector, the same WHERE) takes its rows from here
 * instead of a pass over the column. Only selective filters are kept. */
enum { MEMOS = 4, MEMO_TERMS = 8 };
typedef struct Memo {
    uint64_t version;   /* Table.version (0: empty) */
    Row *const *items;  /* and the table's row array, as a check */
    size_t len, lo, hi, m;
    bool nulls;
    int n;
    NumTerm nt[MEMO_TERMS];
    uint32_t *out;
} Memo;

/* Column c's copy permuted into the order of the ColIndex on icol (its
 * positions array base, n rows, at Table.version version). */
typedef struct OrdCopy {
    int icol;
    const uint32_t *base;
    size_t n;
    uint64_t version, want;
    size_t want_rows; /* … wanted for so many rows at that version */
    uint8_t *kind;
    int64_t *iv;
} OrdCopy;

bool colcache_on(void) {
    static _Thread_local int on = -1;
    if (on < 0) on = strcmp(default_method("filter_scan"), "columns") == 0;
    return on == 1;
}

static size_t nblocks(size_t n) { return (n + CC_B - 1) / CC_B; }

static void cc_resize(ColCache *c, size_t n) {
    if (n <= c->cap) return;
    size_t cap = n + n / 4 + 16, ob = nblocks(c->cap), nb = nblocks(cap);
    c->kind = mem_realloc(c->kind, cap);
    c->iv = mem_realloc(c->iv, sizeof(int64_t) * cap);
    c->i8 = mem_realloc(c->i8, cap);
    c->i16 = mem_realloc(c->i16, sizeof(int16_t) * cap);
    c->rows = mem_realloc(c->rows, sizeof(Row *) * cap);
    for (size_t i = c->cap; i < cap; i++) c->rows[i] = NULL;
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
    size_t from = (n < c->n ? n : c->n) / CC_B, to = nblocks(n > c->n ? n : c->n);
    for (size_t b = from; b < to; b++) c->bver[b] = UINT64_MAX;
    c->n = n;
}

static inline bool has_long_text(const ColCache *c) {
    return __atomic_load_n(&c->long_text, __ATOMIC_RELAXED);
}

static void cc_read(ColCache *c, size_t i, Row *r) {
    row_ref(r);
    if (c->rows[i]) row_unref(c->rows[i]);
    c->rows[i] = r;
    Value v = r->vals[c->col];
    if (v.type == VT_NULL) {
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
        c->iv[i] = (int64_t)text_prefix(v.u.s, v.n);
        if (!text_whole(v.u.s, v.n)) __atomic_store_n(&c->long_text, true, __ATOMIC_RELAXED); /* (several threads fill) */
    } else {
        c->kind[i] = 3;
        c->iv[i] = 0;
    }
    c->i8[i] = 0;
    c->i16[i] = 0;
}

/* Block b's summaries once its rows are read. */
static void cc_block_done(ColCache *c, const Table *t, size_t b) {
    size_t lo = b * CC_B, hi = lo + CC_B < c->n ? lo + CC_B : c->n;
    uint32_t nonint = 0, big = 0, huge = 0;
    for (size_t i = lo; i < hi; i++) {
        nonint += c->kind[i] != 1;
        big += (uint64_t)c->iv[i] + 128 > 255; /* (reals' bits: counted, the block has nonint anyway) */
        huge += (uint64_t)c->iv[i] + 32768 > 65535;
    }
    c->bnonint[b] = nonint;
    c->bsmall[b] = nonint == 0 && big == 0;
    c->bmed[b] = nonint == 0 && huge == 0;
    __atomic_store_n(&c->bver[b], t->version, __ATOMIC_RELEASE);
}

/* Block b up to date: rows whose Row pointer changed are read again, and
 * the block's summaries made again if any was (a write elsewhere in the
 * table changes the version, not these rows). (Build lock held, by this
 * thread or the one that started it.) */
static void cc_block_read(ColCache *c, const Table *t, size_t b) {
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
        cc_read(c, lo + changed[x], items[lo + changed[x]]);
    }
    if (nc || redo) cc_block_done(c, t, b);
    else __atomic_store_n(&c->bver[b], t->version, __ATOMIC_RELEASE);
}

static void cc_block(ColCache *c, const Table *t, size_t b) {
    if (__atomic_load_n(&c->bver[b], __ATOMIC_ACQUIRE) == t->version) return;
    cache_build_lock(c->cs);
    cc_block_read(c, t, b);
    cache_build_unlock(c->cs);
}

/* The copies of rows deleted since they were read leave, those after them
 * move down (as vcache.c's close_gaps), so a DELETE does not have every
 * later row read again; whatever else changed is found by the blocks'
 * Row pointer checks. Gives up on rows put in between, or many changes.
 * (Build lock held.) */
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
    if (ok && gone.len) {
        for (size_t k = 0; k < gone.len; k++) row_unref(c->rows[gone.items[k]]);
        size_t to = gone.items[0];
        for (size_t k = 0; k < gone.len; k++) {
            const size_t from = (size_t)gone.items[k] + 1, end = k + 1 < gone.len ? gone.items[k + 1] : c->n, m = end - from;
            memmove(c->kind + to, c->kind + from, m);
            memmove(c->iv + to, c->iv + from, sizeof *c->iv * m);
            memmove(c->i8 + to, c->i8 + from, m);
            memmove(c->i16 + to, c->i16 + from, sizeof *c->i16 * m);
            memmove(c->rows + to, c->rows + from, sizeof *c->rows * m);
            to += m;
        }
        for (size_t k = to; k < c->n; k++) c->rows[k] = NULL; /* (moved, with their references) */
        /* fewer than a block gone: a block's rows come from it and the next,
         * whose summaries together still hold (version 0: Row pointers are
         * checked, the summaries kept); else they are made again */
        const size_t nb = nblocks(c->n), b0 = gone.items[0] / CC_B;
        for (size_t b = b0; b < nb; b++) {
            const bool two = b + 1 < nb, redo = gone.len >= CC_B || b >= nblocks(to) || c->bver[b] == UINT64_MAX ||
                                              (two && c->bver[b + 1] == UINT64_MAX);
            if (!redo && two) {
                c->bnonint[b] += c->bnonint[b + 1];
                c->bsmall[b] = c->bsmall[b] && c->bsmall[b + 1];
                c->bmed[b] = c->bmed[b] && c->bmed[b + 1];
            }
            c->bver[b] = redo ? UINT64_MAX : exact ? t->version : 0;
        }
        c->n = to;
    }
    /* the blocks before: their rows were all compared (cc_len marks a block
     * the table's end moved in) */
    const size_t upto = ok && exact ? (gone.len ? gone.items[0] / CC_B : nblocks(c->n)) : 0;
    for (size_t b = 0; b < upto; b++) {
        if (c->bver[b] != UINT64_MAX) c->bver[b] = t->version;
    }
    vec_free(&gone);
}

static ColCache *cc_find(CacheSet *cs, int col) {
    ColCache *c = cs->colcache;
    while (c && c->col != col) c = c->next;
    return c;
}

static ColCache *cc_new(CacheSet *cs, int col) {
    ColCache *c = xcalloc(1, sizeof *c);
    c->cs = cs;
    c->col = col;
    c->next = cs->colcache;
    cs->colcache = c;
    return c;
}

static ColCache *cc_get(Table *t, int col) {
    if (col < 0 || col >= t->ncols || t->rows.len >= CC_UNDECIDED) return NULL;
    CacheSet *cs = cache_use(t);
    if (!cs) return NULL;
    cache_build_lock(cs);
    ColCache *c = cc_find(cs, col);
    if (!c) c = cc_new(cs, col);
    if (c->n && c->aligned != t->version && !table_grown_since(t, c->aligned)) cc_close_gaps(c, t);
    c->aligned = t->version;
    cc_len(c, t);
    cache_build_unlock(cs);
    return c;
}

bool colcache_view(Table *t, int col, ColView *v) {
    ColCache *c = cc_get(t, col);
    if (!c) return false;
    for (size_t b = 0; b < nblocks(c->n); b++) cc_block(c, t, b);
    *v = (ColView){c->kind, c->iv, c->n};
    return true;
}

bool colcache_view_sorted(Table *t, int col, ColView *v) {
    if (!colcache_view(t, col, v)) return false;
    ColCache *c = cc_find(cache_use(t), col); /* (cc_get made it: the set is held) */
    if (__atomic_load_n(&c->sorted_at, __ATOMIC_ACQUIRE) != t->version + 1) {
        cache_build_lock(c->cs);
        bool ok = true;
        for (size_t b = 0; b < nblocks(c->n) && ok; b++) ok = c->bnonint[b] == 0; /* (a quick no for most columns) */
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
    if (m) cache_build_lock(cs[0]->cs);
    for (size_t b = 0; b < nblocks(len); b++) {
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
                if (need[k]->rows[i] != r) cc_read(need[k], i, r);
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

/* A copy is worth making for the second query at one table version, once
 * the queries have wanted an eighth of the rows. */
static bool pays(uint64_t *want, size_t *want_rows, const Table *t, size_t rows) {
    const bool again = *want == t->version + 1;
    *want = t->version + 1;
    *want_rows = (again ? *want_rows : 0) + rows;
    return again && *want_rows >= t->rows.len / 8;
}

static bool view_cheap(CacheSet *cs, Table *t, int col, size_t rows, ColView *v) {
    ColCache *c = cc_find(cs, col);
    if (c && c->n == t->rows.len) {
        bool fresh = true;
        for (size_t b = 0; b < nblocks(c->n) && fresh; b++) fresh = c->bver[b] == t->version;
        if (fresh) {
            *v = (ColView){c->kind, c->iv, c->n};
            return true;
        }
    }
    if (!c) c = cc_new(cs, col);
    return pays(&c->want, &c->want_rows, t, rows) && colcache_view(t, col, v);
}

bool colcache_view_cheap(Table *t, int col, size_t rows, ColView *v) {
    if (col < 0 || col >= t->ncols || t->rows.len >= CC_UNDECIDED) return false;
    CacheSet *cs = cache_use(t);
    if (!cs) return false;
    cache_build_lock(cs);
    bool ok = view_cheap(cs, t, col, rows, v);
    cache_build_unlock(cs);
    return ok;
}

void colcache_free_all(struct ColCache *first) {
    for (ColCache *c = first, *next; c; c = next) {
        next = c->next;
        for (size_t i = 0; i < c->cap; i++) {
            if (c->rows[i]) row_unref(c->rows[i]);
        }
        mem_free(c->kind);
        mem_free(c->iv);
        mem_free(c->rows);
        mem_free(c->bver);
        mem_free(c->bnonint);
        mem_free(c->i8);
        mem_free(c->bsmall);
        mem_free(c->i16);
        mem_free(c->bmed);
        for (int k = 0; c->memo && k < MEMOS; k++) free(c->memo[k].out);
        free(c->memo);
        for (int k = 0; k < c->nord; k++) {
            mem_free(c->ord[k].kind);
            mem_free(c->ord[k].iv);
        }
        free(c->ord);
        free(c);
    }
}

static bool view_ordered(const CacheSet *cs, const Table *t, int col, const uint32_t *slice, size_t rows, ColView *out,
                         size_t *off) {
    const ColIndex *ci = NULL;
    for (const ColIndex *x = __atomic_load_n(&t->colidx, __ATOMIC_ACQUIRE); x && !ci; x = x->next) {
        if (x->pos && __atomic_load_n(&x->version, __ATOMIC_ACQUIRE) == t->version && x->nrows == t->rows.len && slice >= x->pos && slice < x->pos + x->nrows)
            ci = x;
    }
    ColCache *c = cc_find((CacheSet *)cs, col);
    if (!ci || !c || c->n != t->rows.len) return false;
    for (size_t b = 0; b < nblocks(c->n); b++) {
        if (c->bver[b] != t->version) return false; /* (the caller's view is fresh: this is a check) */
    }
    OrdCopy *o = NULL;
    for (int k = 0; k < c->nord && !o; k++) {
        if (c->ord[k].icol == ci->col) o = &c->ord[k];
    }
    if (!o) {
        c->ord = xrealloc(c->ord, sizeof(OrdCopy) * (size_t)(c->nord + 1));
        o = &c->ord[c->nord++];
        memset(o, 0, sizeof *o);
        o->icol = ci->col;
    }
    if (!(o->kind && o->version == t->version && o->base == ci->pos && o->n == ci->nrows)) {
        if (!pays(&o->want, &o->want_rows, t, rows)) return false;
        size_t n = ci->nrows;
        o->kind = mem_realloc(o->kind, n + 1);
        o->iv = mem_realloc(o->iv, sizeof(int64_t) * (n + 1));
        for (size_t j = 0; j < n; j++) {
            if (j + 16 < n) __builtin_prefetch(&c->iv[ci->pos[j + 16]]);
            o->kind[j] = c->kind[ci->pos[j]];
            o->iv[j] = c->iv[ci->pos[j]];
        }
        o->base = ci->pos;
        o->n = n;
        o->version = t->version;
    }
    *out = (ColView){o->kind, o->iv, o->n};
    *off = (size_t)(slice - ci->pos);
    return true;
}

bool colcache_view_ordered(Table *t, int col, const uint32_t *slice, size_t rows, ColView *out, size_t *off) {
    CacheSet *cs = cache_use(t);
    if (!cs) return false;
    cache_build_lock(cs);
    bool ok = view_ordered(cs, t, col, slice, rows, out, off);
    cache_build_unlock(cs);
    return ok;
}

/* ---- filtering ---- */

static bool op_holds(OpKind op, int c) {
    switch (op) {
    case OP_EQ: return c == 0;
    case OP_NE: return c != 0;
    case OP_LT: return c < 0;
    case OP_LE: return c <= 0;
    case OP_GT: return c > 0;
    default: return c >= 0;
    }
}

/* 1 passes, 0 fails, -1 undecided (as vecscan's num_test; NULL is
 * undecided with nu). */
static int test_one(const ColCache *c, size_t i, const NumTerm *t, bool nu) {
    uint8_t k = c->kind[i];
    if (t->k.type == VT_NULL) return (k == 0) == (t->op == OP_EQ);
    if (t->k.type == VT_TEXT) {
        if (k != 4) return k || nu ? -1 : 0;
        const uint64_t p = (uint64_t)c->iv[i];
        if (p != t->prefix) return op_holds(t->op, p < t->prefix ? -1 : 1);
        return t->whole && !has_long_text(c) ? op_holds(t->op, 0) : -1;
    }
    if (k == 0) return nu ? -1 : 0;
    if (k >= 3) return -1;
    Value v;
    if (k == 1) {
        v = v_int(c->iv[i]);
    } else {
        double d;
        memcpy(&d, &c->iv[i], sizeof d);
        v = v_real(d);
    }
    return op_holds(t->op, value_compare(v, t->k));
}

/* The first term over [lo, hi) when its column holds only integers and
 * the constant is an integer: one compare per row, no branches. */
static size_t first_int(const ColCache *c, const NumTerm *t, size_t lo, size_t hi, uint32_t *out) {
    const int64_t *iv = c->iv, k = t->k.u.i;
    size_t m = 0;
    switch (t->op) {
    case OP_EQ: for (size_t i = lo; i < hi; i++) { out[m] = (uint32_t)i; m += iv[i] == k; } break;
    case OP_NE: for (size_t i = lo; i < hi; i++) { out[m] = (uint32_t)i; m += iv[i] != k; } break;
    case OP_LT: for (size_t i = lo; i < hi; i++) { out[m] = (uint32_t)i; m += iv[i] < k; } break;
    case OP_LE: for (size_t i = lo; i < hi; i++) { out[m] = (uint32_t)i; m += iv[i] <= k; } break;
    case OP_GT: for (size_t i = lo; i < hi; i++) { out[m] = (uint32_t)i; m += iv[i] > k; } break;
    default: for (size_t i = lo; i < hi; i++) { out[m] = (uint32_t)i; m += iv[i] >= k; } break;
    }
    return m;
}

/* The first term `column = 'text'` when the column's texts are whole in
 * their prefixes: one compare per row (NULLs fail, other kinds are
 * undecided). */
static size_t first_text(const ColCache *c, const NumTerm *t, size_t lo, size_t hi, uint32_t *out) {
    size_t m = 0;
    for (size_t i = lo; i < hi; i++) {
        const uint8_t k = c->kind[i];
        const bool same = k == 4 && (uint64_t)c->iv[i] == t->prefix, other = k != 4 && k != 0;
        out[m] = (uint32_t)i | (other ? CC_UNDECIDED : 0);
        m += same | other;
    }
    return m;
}

#ifdef HAVE_X86
/* first_int over a block whose integers all fit in a byte (k too): 64
 * compares per instruction on the byte copy (8x fewer bytes than the
 * int64 copy: the filter was bound by reading those), passing positions
 * taken from the mask bit by bit. */
#define CC_CMP8_LOOP(pred)                                                                           \
    for (; i + 64 <= hi; i += 64) {                                                                    \
        uint64_t mk = _mm512_cmp_epi8_mask(_mm512_loadu_si512((const void *)(v + i)), kv, pred);      \
        while (mk) {                                                                                 \
            out[m++] = (uint32_t)(i + (size_t)__builtin_ctzll(mk));                                  \
            mk &= mk - 1;                                                                            \
        }                                                                                            \
    }
__attribute__((target("avx512f,avx512bw"))) static size_t first_i8_512(const int8_t *v, int8_t k, OpKind op,
                                                                      size_t lo, size_t hi, uint32_t *out) {
    size_t m = 0, i = lo;
    __m512i kv = _mm512_set1_epi8(k);
    switch (op) {
    case OP_EQ: CC_CMP8_LOOP(_MM_CMPINT_EQ) break;
    case OP_NE: CC_CMP8_LOOP(_MM_CMPINT_NE) break;
    case OP_LT: CC_CMP8_LOOP(_MM_CMPINT_LT) break;
    case OP_LE: CC_CMP8_LOOP(_MM_CMPINT_LE) break;
    case OP_GT: CC_CMP8_LOOP(_MM_CMPINT_NLE) break;
    default: CC_CMP8_LOOP(_MM_CMPINT_NLT) break;
    }
    for (; i < hi; i++) { /* the last few */
        int8_t x = v[i];
        bool pass = op == OP_EQ ? x == k : op == OP_NE ? x != k : op == OP_LT ? x < k : op == OP_LE ? x <= k
                  : op == OP_GT ? x > k : x >= k;
        out[m] = (uint32_t)i;
        m += pass;
    }
    return m;
}
#undef CC_CMP8_LOOP

/* The same over the 16-bit copy (values that fit in 16 bits; k too): 32
 * compares per instruction, a quarter of the int64 copy's bytes. */
#define CC_CMP16_LOOP(pred)                                                                          \
    for (; i + 32 <= hi; i += 32) {                                                                    \
        uint32_t mk = _mm512_cmp_epi16_mask(_mm512_loadu_si512((const void *)(v + i)), kv, pred);     \
        while (mk) {                                                                                 \
            out[m++] = (uint32_t)(i + (size_t)__builtin_ctz(mk));                                    \
            mk &= mk - 1;                                                                            \
        }                                                                                            \
    }
__attribute__((target("avx512f,avx512bw"))) static size_t first_i16_512(const int16_t *v, int16_t k, OpKind op,
                                                                       size_t lo, size_t hi, uint32_t *out) {
    size_t m = 0, i = lo;
    __m512i kv = _mm512_set1_epi16(k);
    switch (op) {
    case OP_EQ: CC_CMP16_LOOP(_MM_CMPINT_EQ) break;
    case OP_NE: CC_CMP16_LOOP(_MM_CMPINT_NE) break;
    case OP_LT: CC_CMP16_LOOP(_MM_CMPINT_LT) break;
    case OP_LE: CC_CMP16_LOOP(_MM_CMPINT_LE) break;
    case OP_GT: CC_CMP16_LOOP(_MM_CMPINT_NLE) break;
    default: CC_CMP16_LOOP(_MM_CMPINT_NLT) break;
    }
    for (; i < hi; i++) { /* the last few */
        int16_t x = v[i];
        bool pass = op == OP_EQ ? x == k : op == OP_NE ? x != k : op == OP_LT ? x < k : op == OP_LE ? x <= k
                  : op == OP_GT ? x > k : x >= k;
        out[m] = (uint32_t)i;
        m += pass;
    }
    return m;
}
#undef CC_CMP16_LOOP

static bool use_i8(void) {
    static _Thread_local int on = -1;
    if (on < 0) on = __builtin_cpu_supports("avx512f") && __builtin_cpu_supports("avx512bw");
    return on == 1;
}
#endif

/* A big copy's first fill, block ranges on all cores: reading the rows
 * is bound by memory latency (1M rows: ~30 ms on one core). Only a
 * never-read copy: it holds no rows yet, so the threads only add
 * references, each to rows of its own blocks. */
typedef struct FillJob {
    ColCache *c;
    const Table *t;
    size_t b0, b1;
} FillJob;

static void *cc_fill_run(void *arg) {
    FillJob *j = arg;
    for (size_t b = j->b0; b < j->b1; b++) cc_block_read(j->c, j->t, b);
    return NULL;
}

static void cc_first_fill(ColCache *c, const Table *t) {
    enum { MIN_BLOCKS = 32 };
    size_t nb = nblocks(c->n);
    int nt = threads_max();
    if ((size_t)nt > nb / 8) nt = (int)(nb / 8);
    if (nb < MIN_BLOCKS || nt < 2) return;
    if (__atomic_load_n(&c->bver[0], __ATOMIC_ACQUIRE) != UINT64_MAX) return; /* (read before) */
    cache_build_lock(c->cs);
    bool empty = true;
    for (size_t b = 0; b < nb && empty; b++) empty = c->bver[b] == UINT64_MAX;
    if (!empty) {
        cache_build_unlock(c->cs);
        return;
    }
    FillJob *jobs = xmalloc(sizeof *jobs * (size_t)nt);
    for (int k = 0; k < nt; k++) jobs[k] = (FillJob){c, t, nb * (size_t)k / (size_t)nt, nb * (size_t)(k + 1) / (size_t)nt};
    threads_run(jobs, sizeof *jobs, nt, cc_fill_run);
    free(jobs);
    cache_build_unlock(c->cs);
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
                if (j->c[k]->rows[i] != items[i]) cc_read(j->c[k], i, items[i]);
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
    const size_t nb = nblocks(t->rows.len);
    int nt = threads_max();
    if ((size_t)nt > nb) nt = (int)nb;
    if (nt >= 1) {
        LoadJob *jobs = xmalloc(sizeof *jobs * (size_t)nt);
        for (int k = 0; k < nt; k++) jobs[k] = (LoadJob){cs, n, t, nb * (size_t)k / (size_t)nt, nb * (size_t)(k + 1) / (size_t)nt};
        threads_run(jobs, sizeof *jobs, nt, cc_load_run);
        free(jobs);
    }
    cache_build_unlock(cs[0]->cs);
}

static bool same_term(const NumTerm *a, const NumTerm *b) {
    if (a->col != b->col || a->op != b->op || a->k.type != b->k.type) return false;
    if (a->k.type == VT_NULL) return true;
    if (a->k.type == VT_TEXT) return a->whole && b->whole && a->prefix == b->prefix;
    return
           (a->k.type == VT_INT ? a->k.u.i == b->k.u.i : memcmp(&a->k.u.r, &b->k.u.r, sizeof a->k.u.r) == 0);
}

static Memo *memo_find(ColCache *c, const Table *t, const NumTerm *nt, int n, size_t lo, size_t hi, bool nulls) {
    for (int k = 0; c->memo && k < MEMOS; k++) {
        Memo *x = &c->memo[k];
        bool same = x->version == t->version && x->items == t->rows.items && x->len == t->rows.len && x->lo == lo &&
                    x->hi == hi && x->nulls == nulls && x->n == n;
        for (int j = 0; same && j < n; j++) same = same_term(&x->nt[j], &nt[j]);
        if (same) return x;
    }
    return NULL;
}

static void memo_put(ColCache *c, const Table *t, const NumTerm *nt, int n, size_t lo, size_t hi, bool nulls,
                     const uint32_t *out, size_t m) {
    if (n > MEMO_TERMS || m > (hi - lo) / 8 + 64) return;
    for (int j = 0; j < n; j++) { /* (a longer text would have to be copied) */
        if (nt[j].k.type == VT_TEXT && !nt[j].whole) return;
    }
    if (!c->memo) c->memo = xcalloc(MEMOS, sizeof *c->memo);
    Memo *x = &c->memo[0]; /* the oldest goes */
    for (int k = 1; k < MEMOS; k++) {
        if (c->memo[k].version < x->version) x = &c->memo[k];
    }
    free(x->out);
    *x = (Memo){t->version, t->rows.items, t->rows.len, lo, hi, m, nulls, n, {{0}}, xmalloc(sizeof *out * (m + 1))};
    memcpy(x->nt, nt, sizeof *nt * (size_t)n);
    if (m) memcpy(x->out, out, sizeof *out * m);
}

static size_t filter(Table *t, ColCache **cs, const NumTerm *nt, int n, size_t lo, size_t hi, bool nulls_undecided,
                     uint32_t *out);

size_t colcache_filter(Table *t, const NumTerm *nt, int n, size_t lo, size_t hi, bool nulls_undecided,
                       uint32_t *out) {
    enum { MAXT = 8 };
    if (n < 1 || n > MAXT || hi > t->rows.len || lo > hi) return (size_t)-1;
    ColCache *cs[MAXT];
    for (int j = 0; j < n; j++) {
        if (!(cs[j] = cc_get(t, nt[j].col))) return (size_t)-1;
    }
    cache_build_lock(cs[0]->cs);
    const Memo *x = memo_find(cs[0], t, nt, n, lo, hi, nulls_undecided);
    size_t m = x ? x->m : 0;
    if (m) memcpy(out, x->out, sizeof *out * m);
    cache_build_unlock(cs[0]->cs);
    if (x) return m;
    for (int j = 0; j < n; j++) cc_first_fill(cs[j], t);
    m = filter(t, cs, nt, n, lo, hi, nulls_undecided, out);
    cache_build_lock(cs[0]->cs);
    memo_put(cs[0], t, nt, n, lo, hi, nulls_undecided, out, m);
    cache_build_unlock(cs[0]->cs);
    return m;
}

static size_t filter(Table *t, ColCache **cs, const NumTerm *nt, int n, size_t lo, size_t hi, bool nulls_undecided,
                     uint32_t *out) {
    size_t m = 0;
    for (size_t b0 = lo; b0 < hi;) { /* block by block */
        size_t b = b0 / CC_B, b1 = (b + 1) * CC_B < hi ? (b + 1) * CC_B : hi;
        for (int j = 0; j < n; j++) cc_block(cs[j], t, b);
        size_t start = m;
        if (cs[0]->bnonint[b] == 0 && nt[0].k.type == VT_INT) {
#ifdef HAVE_X86
            int64_t k = nt[0].k.u.i;
            if (cs[0]->bsmall[b] && k >= -128 && k <= 127 && use_i8()) {
                m += first_i8_512(cs[0]->i8, (int8_t)k, nt[0].op, b0, b1, out + m);
            } else if (cs[0]->bmed[b] && k >= INT16_MIN && k <= INT16_MAX && use_i8()) {
                m += first_i16_512(cs[0]->i16, (int16_t)k, nt[0].op, b0, b1, out + m);
            } else
#endif
                m += first_int(cs[0], &nt[0], b0, b1, out + m);
        } else if (nt[0].k.type == VT_TEXT && nt[0].op == OP_EQ && nt[0].whole && !has_long_text(cs[0]) && !nulls_undecided) {
            m += first_text(cs[0], &nt[0], b0, b1, out + m);
        } else {
            for (size_t i = b0; i < b1; i++) {
                int r = test_one(cs[0], i, &nt[0], nulls_undecided);
                if (r) out[m++] = (uint32_t)i | (r < 0 ? CC_UNDECIDED : 0);
            }
        }
        for (int j = 1; j < n; j++) { /* the other terms narrow the block's list */
            size_t o = start;
            for (size_t x = start; x < m; x++) {
                uint32_t p = out[x], i = p & ~CC_UNDECIDED;
                int r = test_one(cs[j], i, &nt[j], nulls_undecided);
                if (r == 0) continue;
                out[o++] = r < 0 ? (p | CC_UNDECIDED) : p;
            }
            m = o;
        }
        b0 = b1;
    }
    return m;
}

size_t colcache_filter_at(Table *t, const NumTerm *nt, int n, const uint32_t *pos, size_t m, bool nulls_undecided, uint32_t *out) {
    enum { MAXT = 8 };
    if (n < 1 || n > MAXT) return (size_t)-1;
    ColCache *cs[MAXT];
    for (int j = 0; j < n; j++) {
        if (!(cs[j] = cc_get(t, nt[j].col))) return (size_t)-1;
        cc_first_fill(cs[j], t);
        for (size_t b = 0; b < nblocks(cs[j]->n); b++) cc_block(cs[j], t, b);
    }
    size_t o = 0;
    for (size_t x = 0; x < m; x++) {
        const uint32_t p = pos[x];
        if (x + 16 < m) __builtin_prefetch(&cs[0]->iv[pos[x + 16]]);
        uint32_t flag = 0;
        int r = 1;
        for (int j = 0; j < n && r; j++) {
            r = test_one(cs[j], p, &nt[j], nulls_undecided);
            if (r < 0) flag = CC_UNDECIDED;
        }
        if (r) out[o++] = p | flag;
    }
    return o;
}

/* ---- single rows ---- */

bool colcache_worth(Table *t, const NumTerm *nt, int n, size_t rows) {
    bool all = true;
    for (int j = 0; j < n; j++) {
        ColCache *c = cc_get(t, nt[j].col);
        if (!c) return false;
        size_t nb = nblocks(c->n), unread = 0;
        for (size_t b = 0; b < nb; b++) unread += __atomic_load_n(&c->bver[b], __ATOMIC_RELAXED) == UINT64_MAX;
        if (unread * 4 <= nb) continue;
        size_t owed = __atomic_add_fetch(&c->owed, rows, __ATOMIC_RELAXED);
        all &= owed > c->n / 8;
    }
    return all;
}

bool colcache_tests(Table *t, const NumTerm *nt, int n, ColTests *out) {
    if (n < 1 || n > (int)(sizeof out->t / sizeof *out->t)) return false;
    out->n = n;
    for (int j = 0; j < n; j++) {
        ColCache *c = cc_get(t, nt[j].col);
        if (!c) return false;
        cc_first_fill(c, t);
        bool ints = true, small = true, medium = true;
        for (size_t b = 0; b < nblocks(c->n); b++) {
            cc_block(c, t, b);
            ints &= c->bnonint[b] == 0;
            small &= c->bsmall[b] != 0;
            medium &= c->bmed[b] != 0;
        }
        const Value k = nt[j].k;
        ints &= k.type == VT_INT;
        out->t[j] = (ColTest){.kind = ints ? NULL : c->kind, .iv = c->iv, .term = nt[j]};
        if (ints && small && k.u.i >= INT8_MIN && k.u.i <= INT8_MAX) out->t[j].i8 = c->i8;
        else if (ints && medium && k.u.i >= INT16_MIN && k.u.i <= INT16_MAX) out->t[j].i16 = c->i16;
    }
    return true;
}

/* The rows of idx (NULL: all m) that pass t; no branch per row. */
#define PASS_LOOP(array, cmp)                                       \
    for (size_t x = 0; x < m; x++) {                               \
        const uint32_t i = idx ? idx[x] : (uint32_t)x;              \
        out[o] = i;                                                 \
        o += (array)[pos[i & ~CC_UNDECIDED]] cmp k;                 \
    }
#define PASS_ALL(array)                                             \
    switch (t->term.op) {                                           \
    case OP_EQ: PASS_LOOP(array, ==) break;                         \
    case OP_NE: PASS_LOOP(array, !=) break;                         \
    case OP_LT: PASS_LOOP(array, <) break;                          \
    case OP_LE: PASS_LOOP(array, <=) break;                         \
    case OP_GT: PASS_LOOP(array, >) break;                          \
    default: PASS_LOOP(array, >=) break;                            \
    }

static size_t pass_one(const ColTest *t, const uint32_t *pos, const uint32_t *idx, size_t m, uint32_t *out) {
    size_t o = 0;
    const int64_t k = t->term.k.u.i;
    if (t->i8) {
        PASS_ALL(t->i8)
    } else if (t->i16) {
        PASS_ALL(t->i16)
    } else if (!t->kind) {
        PASS_ALL(t->iv)
    } else {
        const ColCache c = {.kind = (uint8_t *)t->kind, .iv = (int64_t *)t->iv};
        for (size_t x = 0; x < m; x++) {
            uint32_t i = idx ? idx[x] : (uint32_t)x;
            int r = test_one(&c, pos[i & ~CC_UNDECIDED], &t->term, false);
            if (r) out[o++] = i | (r < 0 ? CC_UNDECIDED : 0);
        }
    }
    return o;
}
#undef PASS_ALL
#undef PASS_LOOP

size_t colcache_pass(const ColTests *c, const uint32_t *pos, size_t m, uint32_t *out) {
    m = pass_one(&c->t[0], pos, NULL, m, out);
    for (int j = 1; j < c->n; j++) m = pass_one(&c->t[j], pos, out, m, out); /* (writes never pass the reads) */
    return m;
}

/* ---- terms ---- */

static bool term_of(EvalCtx *ctx, const Expr *w, const Table *t, bool texts, NumTerm *out) {
    if (w->kind != EX_BINARY) return false;
    OpKind op = w->op;
    if (texts && (op == OP_IS || op == OP_ISNOT) && w->a->kind == EX_COLUMN && w->a->depth == 0 && w->a->col >= 0 &&
        w->a->col < t->ncols && w->b->kind == EX_LITERAL && w->b->lit.type == VT_NULL) {
        *out = (NumTerm){.col = w->a->col, .op = op == OP_IS ? OP_EQ : OP_NE, .k = v_null()};
        return true;
    }
    if (op != OP_EQ && op != OP_NE && op != OP_LT && op != OP_LE && op != OP_GT && op != OP_GE) return false;
    const Expr *c = w->a, *k = w->b;
    if (c->kind != EX_COLUMN) { /* constant op column: flip */
        c = w->b;
        k = w->a;
        op = op == OP_LT ? OP_GT : op == OP_LE ? OP_GE : op == OP_GT ? OP_LT : op == OP_GE ? OP_LE : op;
    }
    if (c->kind != EX_COLUMN || c->depth != 0 || c->col < 0 || c->col >= t->ncols || !k->konst) return false;
    const int aff = col_cmp_aff(t, c->col);
    if (aff == AFF_TEXT && !texts) return false;
    DbError *saved = ctx->err, scratch = {0};
    ctx->err = &scratch;
    Value v;
    bool ok = eval_expr(ctx, k, &v);
    ctx->err = saved;
    if (!ok) return false;
    if (v.type == VT_TEXT && texts && !w->coll && (aff == AFF_TEXT || k->kind == EX_LITERAL) && (aff == AFF_TEXT || aff == AFF_NONE)) {
        *out = (NumTerm){.col = c->col, .op = op, .k = v, .prefix = text_prefix(v.u.s, v.n), .whole = text_whole(v.u.s, v.n)};
        return true;
    }
    if (aff == AFF_TEXT || (v.type != VT_INT && v.type != VT_REAL)) return false;
    *out = (NumTerm){.col = c->col, .op = op, .k = v};
    return true;
}

/* The AND chain's terms in evaluation order (left first). */
static void chain(const Expr *w, const Expr **terms, int *n, int max) {
    if (w->kind == EX_BINARY && w->op == OP_AND && !w->negated) {
        chain(w->a, terms, n, max);
        chain(w->b, terms, n, max);
        return;
    }
    if (*n < max) terms[*n] = w;
    (*n)++;
}

int colcache_terms(EvalCtx *ctx, const Expr *w, const Table *t, NumTerm *out, int max, bool texts, bool *all) {
    enum { MAXC = 64 };
    const Expr *terms[MAXC];
    int n = 0, k = 0;
    *all = false;
    if (!w) return 0;
    chain(w, terms, &n, MAXC);
    if (n > MAXC) return 0;
    while (k < n && k < max && term_of(ctx, terms[k], t, texts, &out[k])) k++;
    *all = k == n;
    return k;
}

bool colcache_settle(EvalCtx *ctx, Expr *w, const Table *t, uint32_t *pos, size_t *m) {
    DbError *saved = ctx->err, scratch = {0};
    ctx->err = &scratch;
    size_t o = 0;
    bool ok = true;
    for (size_t x = 0; x < *m && ok; x++) {
        const uint32_t p = pos[x] & ~CC_UNDECIDED;
        if (pos[x] & CC_UNDECIDED) {
            const Row *r = t->rows.items[p];
            ctx->row = r->vals;
            ctx->rowid = r->rowid;
            Value v;
            ok = eval_expr(ctx, w, &v);
            if (!ok || value_truth(v) != 1) continue;
        }
        pos[o++] = p;
    }
    ctx->err = saved;
    *m = o;
    return ok;
}
