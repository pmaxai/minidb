/* Filters over the column copies (colcopy.c): see colcache.h. */
#include "colcache_int.h"
#include "coltree.h"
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
static inline int test_one(const ColCache *c, size_t i, const NumTerm *t, bool nu);
static inline int test_term(const TermCols *o, size_t i, const NumTerm *t, bool nu) {
    return t->tree ? coltree_at(t->tree, o->c, i, nu) : test_one(o->c[0], i, t, nu);
}

static inline int test_one(const ColCache *c, size_t i, const NumTerm *t, bool nu) {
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

static bool same_term(const NumTerm *a, const NumTerm *b) {
    if (a->tree || b->tree || a->col != b->col || a->op != b->op || a->k.type != b->k.type) return false;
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
        if (nt[j].tree || (nt[j].k.type == VT_TEXT && !nt[j].whole)) return;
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

static size_t filter(Table *t, const TermCols *cs, const NumTerm *nt, int n, size_t lo, size_t hi, bool nulls_undecided,
                     uint32_t *out);

size_t colcache_filter(Table *t, const NumTerm *nt, int n, size_t lo, size_t hi, bool nulls_undecided,
                       uint32_t *out) {
    enum { MAXT = 8 };
    if (n < 1 || n > MAXT || hi > t->rows.len || lo > hi) return (size_t)-1;
    TermCols cs[MAXT];
    for (int j = 0; j < n; j++) {
        if (!term_cols(t, &nt[j], &cs[j])) return (size_t)-1;
    }
    ColCache *first = cs[0].c[0];
    cache_build_lock(first->cs);
    const Memo *x = memo_find(first, t, nt, n, lo, hi, nulls_undecided);
    size_t m = x ? x->m : 0;
    if (m) memcpy(out, x->out, sizeof *out * m);
    cache_build_unlock(first->cs);
    if (x) return m;
    for (int j = 0; j < n; j++) {
        for (int i = 0; i < cs[j].n; i++) cc_first_fill(cs[j].c[i], t);
    }
    m = filter(t, cs, nt, n, lo, hi, nulls_undecided, out);
    cache_build_lock(first->cs);
    memo_put(first, t, nt, n, lo, hi, nulls_undecided, out, m);
    cache_build_unlock(first->cs);
    return m;
}

static size_t filter(Table *t, const TermCols *cs, const NumTerm *nt, int n, size_t lo, size_t hi, bool nulls_undecided,
                     uint32_t *out) {
    size_t m = 0;
    const ColCache *c = cs[0].c[0];
    for (size_t b0 = lo; b0 < hi;) { /* block by block */
        size_t b = b0 / CC_B, b1 = (b + 1) * CC_B < hi ? (b + 1) * CC_B : hi;
        for (int j = 0; j < n; j++) cols_block(&cs[j], t, b);
        size_t start = m;
        if (nt[0].tree) {
            m += coltree_filter(nt[0].tree, cs[0].c, b0, b1, nulls_undecided, out + m);
        } else if (c->bnonint[b] == 0 && nt[0].k.type == VT_INT) {
#ifdef HAVE_X86
            int64_t k = nt[0].k.u.i;
            if (c->bsmall[b] && k >= -128 && k <= 127 && use_i8()) {
                m += first_i8_512(c->i8, (int8_t)k, nt[0].op, b0, b1, out + m);
            } else if (c->bmed[b] && k >= INT16_MIN && k <= INT16_MAX && use_i8()) {
                m += first_i16_512(c->i16, (int16_t)k, nt[0].op, b0, b1, out + m);
            } else
#endif
                m += first_int(c, &nt[0], b0, b1, out + m);
        } else if (nt[0].k.type == VT_TEXT && nt[0].op == OP_EQ && nt[0].whole && !has_long_text(c) && !nulls_undecided) {
            m += first_text(c, &nt[0], b0, b1, out + m);
        } else {
            for (size_t i = b0; i < b1; i++) {
                int r = test_one(c, i, &nt[0], nulls_undecided);
                if (r) out[m++] = (uint32_t)i | (r < 0 ? CC_UNDECIDED : 0);
            }
        }
        for (int j = 1; j < n; j++) { /* the other terms narrow the block's list */
            size_t o = start;
            if (nt[j].tree && (m - start) * 8 > b1 - b0) { /* (all at once: both lists ascend) */
                uint32_t also[CC_B];
                const size_t nalso = coltree_filter(nt[j].tree, cs[j].c, b0, b1, nulls_undecided, also);
                for (size_t x = start, y = 0; x < m && y < nalso;) {
                    const uint32_t p = out[x] & ~CC_UNDECIDED, q = also[y] & ~CC_UNDECIDED;
                    if (p == q) out[o++] = out[x] | also[y];
                    x += p <= q;
                    y += q <= p;
                }
                m = o;
                continue;
            }
            for (size_t x = start; x < m; x++) {
                uint32_t p = out[x], i = p & ~CC_UNDECIDED;
                int r = test_term(&cs[j], i, &nt[j], nulls_undecided);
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
        out->t[j] = (ColTest){.kind = ints ? NULL : c->kind, .iv = c->iv, .long_text = has_long_text(c), .term = nt[j]};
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
        const ColCache c = {.kind = (uint8_t *)t->kind, .iv = (int64_t *)t->iv, .long_text = t->long_text};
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

bool colcache_term(EvalCtx *ctx, const Expr *w, const Table *t, NumTerm *out) {
    if (w->kind != EX_BINARY) return false;
    OpKind op = w->op;
    if ((op == OP_IS || op == OP_ISNOT) && w->a->kind == EX_COLUMN && w->a->depth == 0 && w->a->col >= 0 &&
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
    if (c->kind != EX_COLUMN || c->depth != 0 || c->col < 0 || c->col >= t->ncols || !expr_fixed(k)) return false;
    const int aff = col_cmp_aff(t, c->col);
    DbError *saved = ctx->err, scratch = {0};
    ctx->err = &scratch;
    Value v;
    bool ok = eval_expr(ctx, k, &v);
    ctx->err = saved;
    if (!ok) return false;
    if (v.type == VT_TEXT && !w->coll && (aff == AFF_TEXT || k->kind == EX_LITERAL) && (aff == AFF_TEXT || aff == AFF_NONE)) {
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

/* w as a term, or as a tree of terms. */
static bool any_term(EvalCtx *ctx, const Expr *w, const Table *t, NumTerm *out) {
    if (colcache_term(ctx, w, t, out)) return true;
    const ColTree *x = coltree_of(ctx, w, t);
    if (x) *out = (NumTerm){.col = x->cols[0], .tree = x};
    return x != NULL;
}

int colcache_terms(EvalCtx *ctx, const Expr *w, const Table *t, NumTerm *out, int max, bool *all) {
    enum { MAXC = 64 };
    const Expr *terms[MAXC];
    int n = 0, k = 0;
    *all = false;
    if (!w) return 0;
    chain(w, terms, &n, MAXC);
    if (n > MAXC) return 0;
    while (k < n && k < max && any_term(ctx, terms[k], t, &out[k])) k++;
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
