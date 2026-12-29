/* Filters over the column copies (colcopy.c): see colcache.h. */
#include "colcache_int.h"
#include "coltree_int.h"
#include "bigmem.h"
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

/* ---- filtering ---- */

enum { MAXT = 8 }; /* (terms) */

/* The copies a term reads: one, or its tree's. */
typedef struct TermCols {
    ColCache *c[TREE_COLS];
    int n;
} TermCols;

static bool term_cols(Table *t, const NumTerm *nt, TermCols *o) {
    o->n = nt->tree ? nt->tree->ncols : 1;
    for (int i = 0; i < o->n; i++) {
        if (!(o->c[i] = cc_get(t, nt->tree ? nt->tree->cols[i] : nt->col))) return false;
    }
    return true;
}

static void cols_block(const TermCols *o, const Table *t, size_t b) {
    for (int i = 0; i < o->n; i++) cc_block(o->c[i], t, b);
}

/* 1 passes, 0 fails, -1 undecided (as vecscan's num_test; NULL is
 * undecided with nu). */
static inline int test_one(const ColCache *c, size_t i, const NumTerm *t, bool nu);
static inline int test_term(const TermCols *o, size_t i, const NumTerm *t, bool nu) {
    return t->tree ? coltree_at(t->tree, o->c, i, nu) : test_one(o->c[0], i, t, nu);
}

static inline int test_one(const ColCache *c, size_t i, const NumTerm *t, bool nu) {
    uint8_t k = c->kind[i];
    if (t->k.type == VT_NULL) return k == CC_UNKNOWN ? -1 : (k == 0) == (t->op == OP_EQ);
    if (t->k.type == VT_TEXT) {
        if (k != 4) return k || nu ? -1 : 0;
        if (t->op == OP_EQ || t->op == OP_NE) {
            const int same = text_equals(c, i, &t->key);
            return same < 0 ? -1 : same == (t->op == OP_EQ);
        }
        const int side = text_against(c, i, &t->key);
        return side == 2 ? -1 : op_holds(t->op, side);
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

/* The first term `column op 'text'`, no branch per row (NULLs fail, other
 * kinds and texts that their keys do not tell are undecided). */
static size_t first_text(const ColCache *c, const NumTerm *t, size_t lo, size_t hi, uint32_t *out) {
    uint8_t pass[CC_B], open[CC_B];
    const size_t n = hi - lo;
    const uint8_t *kind = c->kind + lo;
    const uint64_t *v = (const uint64_t *)c->iv + lo, *w = c->i2 ? (const uint64_t *)c->i2 + lo : NULL, a = t->key.a, b = t->key.b;
    const uint32_t *h = w && (t->op == OP_EQ || t->op == OP_NE) ? c->th + lo : NULL; /* (tells more texts apart, but not their order) */
    const bool exact = h ? t->key.whole : texts_exact(c, &t->key);
    const uint8_t less = op_holds(t->op, -1), more = op_holds(t->op, 1), same = exact && op_holds(t->op, 0), ask = !exact;
    for (size_t i = 0; i < n; i++) {
        const uint64_t x = w ? w[i] : b;
        const uint8_t eq = (v[i] == a) & (x == b) & (!h || h[i] == t->key.h), lt = (v[i] < a) | ((v[i] == a) & (x < b)), text = kind[i] == 4;
        pass[i] = text & ((lt & less) | (((lt | eq) ^ 1) & more) | (eq & same));
        open[i] = (text & eq & ask) | ((text ^ 1) & (kind[i] != 0));
    }
    size_t m = 0;
    for (size_t i = 0; i < n; i++) {
        out[m] = (uint32_t)(lo + i) | (open[i] ? CC_UNDECIDED : 0);
        m += pass[i] | open[i];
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

/* What terms ask for, as bytes: equal keys, the same rows. False: too long
 * to be worth it. */
static bool terms_key(const NumTerm *nt, int n, TermKey *k) {
    k->len = 0;
    for (int j = 0; j < n; j++) {
        if (nt[j].tree ? !coltree_key(nt[j].tree, k) : !term_key(&nt[j], k)) return false;
    }
    return true;
}

static Memo *memo_find(ColCache *c, const Table *t, const TermKey *key, size_t lo, size_t hi, bool nulls) {
    for (int k = 0; c->memo && k < MEMOS; k++) {
        Memo *x = &c->memo[k];
        if (x->version == t->version && x->items == t->rows.items && x->len == t->rows.len && x->lo == lo && x->hi == hi &&
            x->nulls == nulls && x->nkey == key->len && memcmp(x->key, key->b, key->len) == 0) return x;
    }
    return NULL;
}

static void memo_put(ColCache *c, const Table *t, const TermKey *key, size_t lo, size_t hi, bool nulls, const uint32_t *out, size_t m) {
    if (m > (hi - lo) / 8 + 64) return;
    if (!c->memo) c->memo = xcalloc(MEMOS, sizeof *c->memo);
    Memo *x = &c->memo[0];
    for (int k = 1; k < MEMOS; k++) { /* (the one not asked for longest goes) */
        if (c->memo[k].used < x->used) x = &c->memo[k];
    }
    free(x->out);
    free(x->key);
    *x = (Memo){t->version, t->rows.items, t->rows.len, lo, hi, m, nulls, ++c->memo_uses, key->len, xmalloc(key->len + 1), xmalloc(sizeof *out * (m + 1))};
    memcpy(x->key, key->b, key->len);
    if (m) memcpy(x->out, out, sizeof *out * m);
}

static size_t filter(Table *t, const TermCols *cs, const NumTerm *nt, int n, size_t lo, size_t hi, bool nulls_undecided,
                     uint32_t *out);

size_t colcache_filter(Table *t, const NumTerm *nt, int n, size_t lo, size_t hi, bool nulls_undecided,
                       uint32_t *out) {
    if (n < 1 || n > MAXT || hi > t->rows.len || lo > hi) return (size_t)-1;
    TermCols cs[MAXT];
    for (int j = 0; j < n; j++) {
        if (!term_cols(t, &nt[j], &cs[j])) return (size_t)-1;
    }
    ColCache *first = cs[0].c[0];
    TermKey key;
    const bool keyed = terms_key(nt, n, &key);
    cache_build_lock(first->cs);
    Memo *x = keyed ? memo_find(first, t, &key, lo, hi, nulls_undecided) : NULL;
    size_t m = x ? x->m : 0;
    if (m) memcpy(out, x->out, sizeof *out * m);
    if (x) x->used = ++first->memo_uses;
    cache_build_unlock(first->cs);
    if (x) return m;
    for (int j = 0; j < n; j++) {
        for (int i = 0; i < cs[j].n; i++) cc_first_fill(cs[j].c[i], t);
    }
    m = filter(t, cs, nt, n, lo, hi, nulls_undecided, out);
    if (!keyed) return m;
    cache_build_lock(first->cs);
    memo_put(first, t, &key, lo, hi, nulls_undecided, out, m);
    cache_build_unlock(first->cs);
    return m;
}

/* Which terms are tested first: those that few rows pass, for the least work. */
static int term_rank(const NumTerm *t) {
    if (t->tree || t->k.type == VT_NULL) return 2;
    if (t->op == OP_EQ) return t->k.type == VT_TEXT;
    return t->op == OP_NE ? 4 : 3;
}

/* The rows lo … hi - 1 of block b for which an integer column compares with an
 * integer so: m; false: there are other values, or it is another term. */
static bool ints_block(const ColCache *c, const NumTerm *t, size_t b, size_t lo, size_t hi, uint32_t *out, size_t *m) {
    if (t->tree || c->bnonint[b] || t->k.type != VT_INT) return false;
#ifdef HAVE_X86
    const int64_t k = t->k.u.i;
    if (c->bsmall[b] && k >= -128 && k <= 127 && use_i8()) return *m = first_i8_512(c->i8, (int8_t)k, t->op, lo, hi, out), true;
    if (c->bmed[b] && k >= INT16_MIN && k <= INT16_MAX && use_i8()) return *m = first_i16_512(c->i16, (int16_t)k, t->op, lo, hi, out), true;
#endif
    *m = first_int(c, t, lo, hi, out);
    return true;
}

/* Those of the m rows in out that term t lets pass, too. */
static size_t rest_block(const NumTerm *t, const TermCols *cs, bool nulls_undecided, uint32_t *out, size_t m) {
    size_t o = 0;
    for (size_t x = 0; x < m; x++) {
        const uint32_t p = out[x];
        const int r = test_term(cs, p & ~CC_UNDECIDED, t, nulls_undecided);
        if (r == 0) continue;
        out[o++] = r < 0 ? (p | CC_UNDECIDED) : p;
    }
    return o;
}

/* One block, term by term: of all rows at once while many are left. */
static size_t filter_block(const NumTerm *const *nt, const TermCols *const *cs, int n, size_t b, size_t lo, size_t hi, bool nulls_undecided, uint32_t *out) {
    enum { FEW = 16 }; /* (one row by itself costs as much as so many of a block) */
    size_t m = 0, rows = hi - lo;
    int j = 0;
    if ((n == 1 || nt[0]->op == OP_EQ) && ints_block(cs[0]->c[0], nt[0], b, lo, hi, out, &m)) {
        j = 1;
    } else if (n == 1 && !nt[0]->tree && nt[0]->k.type == VT_TEXT && !nulls_undecided) {
        return first_text(cs[0]->c[0], nt[0], lo, hi, out);
    }
    if (!j || (j < n && m * FEW > rows)) {
        Masks all, one;
        size_t left = rows;
        for (j = 0; j < n && left * FEW > rows; j++) {
            colterm_masks(nt[j], cs[j]->c, lo, rows, j ? &one : &all);
            if (j) masks_and(&all, &one, rows);
            left = masks_left(&all, rows, nulls_undecided);
        }
        if (left) m = masks_pick(&all, lo, rows, nulls_undecided, out);
        else m = 0;
    }
    for (; j < n && m; j++) m = rest_block(nt[j], cs[j], nulls_undecided, out, m);
    return m;
}

static size_t filter(Table *t, const TermCols *cs, const NumTerm *nt, int n, size_t lo, size_t hi, bool nulls_undecided,
                     uint32_t *out) {
    const NumTerm *by[MAXT];
    const TermCols *of[MAXT];
    for (int i = 0; i < n; i++) { /* (in their order, but by rank) */
        int j = i;
        for (; j > 0 && term_rank(by[j - 1]) > term_rank(&nt[i]); j--) by[j] = by[j - 1], of[j] = of[j - 1];
        by[j] = &nt[i];
        of[j] = &cs[i];
    }
    size_t m = 0;
    for (size_t b0 = lo; b0 < hi;) { /* block by block */
        const size_t b = b0 / CC_B, b1 = (b + 1) * CC_B < hi ? (b + 1) * CC_B : hi;
        for (int j = 0; j < n; j++) cols_block(&cs[j], t, b);
        m += filter_block(by, of, n, b, b0, b1, nulls_undecided, out + m);
        b0 = b1;
    }
    return m;
}

size_t colcache_filter_at(Table *t, const NumTerm *nt, int n, const uint32_t *pos, size_t m, bool nulls_undecided, uint32_t *out) {
    if (n < 1 || n > MAXT) return (size_t)-1;
    TermCols cs[MAXT];
    for (int j = 0; j < n; j++) {
        if (!term_cols(t, &nt[j], &cs[j])) return (size_t)-1;
        for (int i = 0; i < cs[j].n; i++) {
            ColCache *c = cs[j].c[i];
            cc_first_fill(c, t);
            for (size_t b = 0; b < cc_nblocks(c->n); b++) cc_block(c, t, b);
        }
    }
    size_t o = 0;
    for (size_t x = 0; x < m; x++) {
        const uint32_t p = pos[x];
        if (x + 16 < m) __builtin_prefetch(&cs[0].c[0]->iv[pos[x + 16]]);
        uint32_t flag = 0;
        int r = 1;
        for (int j = 0; j < n && r; j++) {
            r = test_term(&cs[j], p, &nt[j], nulls_undecided);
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
        TermCols o;
        if (!term_cols(t, &nt[j], &o)) return false;
        for (int i = 0; i < o.n; i++) {
            ColCache *c = o.c[i];
            size_t nb = cc_nblocks(c->n), unread = 0;
            for (size_t b = 0; b < nb; b++) unread += __atomic_load_n(&c->bver[b], __ATOMIC_RELAXED) == UINT64_MAX;
            if (unread * 4 <= nb) continue;
            size_t owed = __atomic_add_fetch(&c->owed, rows, __ATOMIC_RELAXED);
            all &= owed > c->n / 8;
        }
    }
    return all;
}

bool colcache_tests(Table *t, const NumTerm *nt, int n, ColTests *out) {
    if (n < 1 || n > (int)(sizeof out->t / sizeof *out->t)) return false;
    out->n = n;
    for (int j = 0; j < n; j++) {
        TermCols o;
        if (!term_cols(t, &nt[j], &o)) return false;
        for (int i = 0; nt[j].tree && i < o.n; i++) {
            cc_first_fill(o.c[i], t);
            for (size_t b = 0; b < cc_nblocks(o.c[i]->n); b++) cc_block(o.c[i], t, b);
        }
        if (nt[j].tree) {
            out->t[j] = (ColTest){.term = nt[j]};
            memcpy(out->t[j].of, o.c, sizeof *o.c * (size_t)o.n);
            continue;
        }
        ColCache *c = o.c[0];
        cc_first_fill(c, t);
        bool ints = true, small = true, medium = true;
        for (size_t b = 0; b < cc_nblocks(c->n); b++) {
            cc_block(c, t, b);
            ints &= c->bnonint[b] == 0;
            small &= c->bsmall[b] != 0;
            medium &= c->bmed[b] != 0;
        }
        const Value k = nt[j].k;
        ints &= k.type == VT_INT;
        out->t[j] = (ColTest){.kind = ints ? NULL : c->kind, .iv = c->iv, .i2 = c->i2, .th = c->th, .exact = texts_exact(c, &nt[j].key), .term = nt[j]};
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
    if (t->term.tree) {
        for (size_t x = 0; x < m; x++) {
            const uint32_t i = idx ? idx[x] : (uint32_t)x;
            const int r = coltree_at(t->term.tree, t->of, pos[i & ~CC_UNDECIDED], false);
            if (r) out[o++] = i | (r < 0 ? CC_UNDECIDED : 0);
        }
    } else if (t->i8) {
        PASS_ALL(t->i8)
    } else if (t->i16) {
        PASS_ALL(t->i16)
    } else if (!t->kind) {
        PASS_ALL(t->iv)
    } else {
        const ColCache c = {.kind = (uint8_t *)t->kind, .iv = (int64_t *)t->iv, .i2 = (int64_t *)t->i2, .th = (uint32_t *)t->th, .long_text = !t->exact, .long_key = !t->exact, .nul_key = !t->exact};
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

/* A subquery with one value for all rows, which is known: it ran, or was
 * bound to be told whether it reads them. */
static bool answered(const Expr *e) { return e->kind == EX_SUBQUERY && !e->rown && !e->subcol && e->sub->ran && !e->sub->correlated && !e->sub->no_memo; }

bool colcache_term(EvalCtx *ctx, const Expr *w, const Table *t, NumTerm *out) {
    if (w->kind != EX_BINARY) return false;
    OpKind op = w->op;
    if ((op == OP_IS || op == OP_ISNOT) && is_copy_column(t, w->a) && w->b->kind == EX_LITERAL && w->b->lit.type == VT_NULL) {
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
    if (!is_copy_column(t, c) || !(expr_fixed(k) || answered(k))) return false;
    const int aff = column_cmp_aff(t, c), of_k = expr_affinity_of(k);
    const bool text = aff == AFF_TEXT, number = aff >= AFF_NUMERIC, k_number = of_k >= AFF_NUMERIC;
    if ((k_number && !number) || (of_k == AFF_TEXT && aff == -1)) return false; /* (the column's side is converted) */
    DbError *saved = ctx->err, scratch = {0};
    ctx->err = &scratch;
    Value v;
    bool ok = eval_expr(ctx, k, &v);
    ctx->err = saved;
    if (!ok) return false;
    if (number ? v.type == VT_TEXT : text && of_k == -1) v = apply_affinity(ctx->arena, v, number ? AFF_NUMERIC : AFF_TEXT); /* (not for a column without a type) */
    if (v.type == VT_TEXT && !w->coll && !number) {
        *out = (NumTerm){.col = c->col, .op = op, .k = v, .key = text_key(v.u.s, v.n)};
        return true;
    }
    if (text || (v.type != VT_INT && v.type != VT_REAL)) return false;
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

/* w as a term, or as a tree of terms. */
static bool plain_term(EvalCtx *ctx, const Expr *w, const Table *t, NumTerm *out) {
    static const Expr zero = {.kind = EX_LITERAL, .lit = {.type = VT_INT}, .aff = -1, .konst = true};
    const bool truth = w->kind == EX_COLUMN && !w->depth && (w->col >= COMPUTED ? w->number : w->aff >= AFF_NUMERIC); /* (WHERE flag, or a copy of the values of a LIKE) */
    const Expr not_zero = {.kind = EX_BINARY, .op = OP_NE, .a = (Expr *)w, .b = (Expr *)&zero};
    if (colcache_term(ctx, truth ? &not_zero : w, t, out)) return true;
    const ColTree *x = coltree_of(ctx, w, t);
    if (x) *out = (NumTerm){.col = x->cols[0], .tree = x};
    return x != NULL;
}

/* About how many of `rows` those of the n terms let through that `done` says. */
static size_t rows_left(EvalCtx *ctx, const Expr *const *terms, int n, uint64_t done, const Table *t, size_t rows) {
    enum { SAMPLE = 64 };
    if (!done || !rows) return rows;
    const Value *row0 = ctx->row;
    const int64_t rowid0 = ctx->rowid;
    size_t kept = 0;
    for (size_t i = 0; i < SAMPLE; i++) {
        const Row *r = t->rows.items[i * t->rows.len / SAMPLE];
        ctx->row = r->vals;
        ctx->rowid = r->rowid;
        Value v = v_int(1);
        for (int j = 0; j < n && value_truth(v) == 1; j++) {
            if ((done >> j & 1) && !eval_quiet(ctx, terms[j], &v)) v = v_null();
        }
        kept += value_truth(v) == 1;
    }
    ctx->row = row0;
    ctx->rowid = rowid0;
    return kept * rows / SAMPLE + 1;
}

int colcache_terms_of(EvalCtx *ctx, const Expr *const *terms, int n, const Table *t, size_t *rows, NumTerm *out, int max, uint64_t *done) {
    int k = 0;
    *done = 0;
    if (n > 64) return 0;
    for (int j = 0; j < n && k < max; j++) {
        if (plain_term(ctx, terms[j], t, &out[k])) *done |= 1ull << j, k++;
    }
    const uint64_t all = n == 64 ? ~0ull : (1ull << n) - 1;
    if (*done == all || k == max) return k;
    *rows = rows_left(ctx, terms, n, *done, t, *rows); /* (the others where it is worth it for the rows these leave) */
    for (int j = 0; j < n && k < max; j++) {
        const Expr *x = *done >> j & 1 ? NULL : computed_term(ctx, terms[j], t, *rows);
        if (x && plain_term(ctx, x, t, &out[k])) *done |= 1ull << j, k++;
    }
    return k;
}

int colcache_terms(EvalCtx *ctx, const Expr *w, const Table *t, size_t rows, NumTerm *out, int max, bool *all) {
    enum { MAXC = 64 };
    const Expr *terms[MAXC];
    int n = 0;
    uint64_t done;
    *all = false;
    if (!w) return 0;
    chain(w, terms, &n, MAXC);
    if (n > MAXC) return 0;
    const int k = colcache_terms_of(ctx, terms, n, t, &rows, out, max, &done);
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
            bool yes;
            ok = eval_test(ctx, w, false, &yes);
            if (!ok || !yes) continue;
        }
        pos[o++] = p;
    }
    ctx->err = saved;
    *m = o;
    return ok;
}
