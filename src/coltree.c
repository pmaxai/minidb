/* Conditions of several terms over the column copies: see coltree.h. */
#include "coltree.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "colcache_int.h"
#include "eval.h"
#include "functions.h"
#include "narrow_int.h"

#if defined(__x86_64__)
#include <immintrin.h>
#define AVX2 __attribute__((target("avx2")))
#ifdef __clang__
#define AVX512 __attribute__((target("avx512f,avx512bw,avx512vl,avx512dq")))
#else
#define AVX512 __attribute__((target("avx512f,avx512bw,avx512vl,avx512dq,prefer-vector-width=512")))
#endif
#define HAVE_X86 1
#endif
#define INLINE static inline __attribute__((always_inline))

enum { NODES = 32, LIST_FEW = 12, BITS_MOST = 1 << 22 };

/* The values of an IN list as the copies hold them. */
typedef struct TreeList {
    int nint, ntext;
    const int64_t *ints;    /* ascending; numbers without a fraction are here */
    const uint64_t *bits;   /* … as bits from ints[0] on, if they lie close together (NULL: not) */
    int nreal;
    const double *reals;    /* ascending */
    const TextKey *texts;   /* ascending */
    const uint64_t *hashed[2]; /* more than a few texts: a bit for each text's hash_bits bits of hash, by a, or by a and b (columns that have both); NULL: none */
    int hash_bits;
    bool null;              /* a NULL is among them: no other value is known to be none of them */
    bool none;              /* there are no values at all */
} TreeList;

typedef struct TreeNode {
    enum { TN_TERM, TN_LIST, TN_AND, TN_OR, TN_NOT } kind;
    int slot;              /* TN_TERM, TN_LIST: its column among the tree's */
    NumTerm t;             /* TN_TERM */
    int64_t mod;           /* … on column % mod (0: on the column) */
    TreeList list;
    const struct TreeNode *a, *b;
} TreeNode;

/* ---- making ---- */

typedef struct Build {
    EvalCtx *ctx;
    const Table *t;
    ColTree *tree;
    int nodes;
} Build;

static TreeNode *node_new(Build *b, int kind) {
    if (b->nodes == NODES) return NULL;
    b->nodes++;
    TreeNode *n = arena_alloc(b->ctx->arena, sizeof *n);
    n->kind = kind;
    return n;
}

/* The place of a column among the tree's, or -1. */
static int slot_of(Build *b, int col) {
    ColTree *x = b->tree;
    for (int i = 0; i < x->ncols; i++) {
        if (x->cols[i] == col) return i;
    }
    if (x->ncols == TREE_COLS) return -1;
    x->cols[x->ncols] = col;
    return x->ncols++;
}

static bool own_column(const Build *b, const Expr *e) { return is_copy_column(b->t, e); }

static const TreeNode *leaf(Build *b, NumTerm t, int64_t mod) {
    const int slot = slot_of(b, t.col);
    TreeNode *n = slot < 0 ? NULL : node_new(b, TN_TERM);
    if (!n) return NULL;
    n->slot = slot;
    n->t = t;
    n->mod = mod;
    return n;
}

static const TreeNode *not_of(Build *b, const TreeNode *a) {
    TreeNode *n = a ? node_new(b, TN_NOT) : NULL;
    if (n) n->a = a;
    return n;
}

/* `column % constant op constant`. */
static const TreeNode *mod_term(Build *b, const Expr *w) {
    if (w->kind != EX_BINARY || (w->op != OP_EQ && w->op != OP_NE && w->op != OP_LT && w->op != OP_LE && w->op != OP_GT && w->op != OP_GE)) return NULL;
    const bool turned = w->a->konst;
    const Expr *m = turned ? w->b : w->a, *k = turned ? w->a : w->b;
    if (m->kind != EX_BINARY || m->op != OP_MOD || !own_column(b, m->a) || !m->b->konst || !k->konst) return NULL;
    Value by, v;
    if (!eval_quiet(b->ctx, m->b, &by) || !eval_quiet(b->ctx, k, &v) || by.type != VT_INT || by.u.i < 1 || (v.type != VT_INT && v.type != VT_REAL)) return NULL;
    const OpKind op = !turned ? w->op : w->op == OP_LT ? OP_GT : w->op == OP_LE ? OP_GE : w->op == OP_GT ? OP_LT : w->op == OP_GE ? OP_LE : w->op;
    return leaf(b, (NumTerm){.col = m->a->col, .op = op, .k = v}, by.u.i);
}

static int by_real(const void *a, const void *b) {
    const double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}
static int by_key(const void *a, const void *b) {
    const TextKey *x = a, *y = b;
    if (x->a != y->a) return x->a > y->a ? 1 : -1;
    return x->b != y->b ? (x->b > y->b ? 1 : -1) : (x->h > y->h) - (x->h < y->h);
}

/* v is an integer, as an INTEGER or a REAL without a fraction. */
static bool whole_number(Value v, int64_t *i) {
    if (v.type == VT_INT) return *i = v.u.i, true;
    if (!(v.u.r >= -9223372036854775808.0 && v.u.r < 9223372036854775808.0) || v.u.r != trunc(v.u.r)) return false;
    return *i = (int64_t)v.u.r, true;
}

static inline uint64_t key_hash_bits(uint64_t a, uint64_t b, int bits) { return ((a ^ (b * 0xC2B2AE3D27D4EB4FULL)) * 0x9E3779B97F4A7C15ULL) >> (64 - bits); }

/* Most texts of a column are in no long list, and one bit says so. */
static void hash_texts(TreeList *l, Arena *a) {
    if (l->ntext <= LIST_FEW) return;
    l->hash_bits = 12;
    while (l->hash_bits < 24 && ((size_t)1 << l->hash_bits) < (size_t)l->ntext * 16) l->hash_bits++;
    for (int both = 0; both < 2; both++) {
        uint64_t *bits = arena_alloc(a, (size_t)8 << (l->hash_bits - 6));
        for (int i = 0; i < l->ntext; i++) {
            const uint64_t at = key_hash_bits(l->texts[i].a, both ? l->texts[i].b : 0, l->hash_bits);
            bits[at / 64] |= 1ull << (at % 64);
        }
        l->hashed[both] = bits;
    }
}

static const TreeNode *list_term(Build *b, const Expr *w) {
    EvalCtx *ctx = b->ctx;
    Arena *a = ctx->arena;
    if (!own_column(b, w->a) || w->coll || w->rown) return NULL;
    Value *v;
    int n;
    if (!narrow_in_list(ctx, w, column_cmp_aff(b->t, w->a), INT32_MAX / 2, &v, &n)) return NULL;
    const int slot = slot_of(b, w->a->col);
    TreeNode *x = slot < 0 ? NULL : node_new(b, TN_LIST);
    if (!x) return NULL;
    x->slot = slot;
    TreeList *l = &x->list;
    int64_t *ints = arena_alloc_raw(a, sizeof *ints * ((size_t)n + 1));
    double *reals = arena_alloc_raw(a, sizeof *reals * ((size_t)n + 1));
    TextKey *texts = arena_alloc_raw(a, sizeof *texts * ((size_t)n + 1));
    for (int i = 0; i < n; i++) {
        if (v[i].type == VT_INT || v[i].type == VT_REAL) {
            if (whole_number(v[i], &ints[l->nint])) l->nint++;
            else reals[l->nreal++] = v[i].u.r;
        } else if (v[i].type == VT_TEXT) {
            texts[l->ntext++] = text_key(v[i].u.s, v[i].n);
        } /* (others: the copies leave such values undecided) */
    }
    ints_sort(ints, (size_t)l->nint);
    qsort(reals, (size_t)l->nreal, sizeof *reals, by_real);
    qsort(texts, (size_t)l->ntext, sizeof *texts, by_key);
    int m = 0;
    for (int i = 0; i < l->ntext; i++) { /* (each once; one that is not whole leaves its key undecided) */
        if (m && by_key(&texts[m - 1], &texts[i]) == 0) {
            texts[m - 1].whole = texts[m - 1].whole && texts[i].whole;
            texts[m - 1].one = texts[m - 1].one && texts[i].one;
        } else {
            texts[m++] = texts[i];
        }
    }
    l->ntext = m;
    l->ints = ints;
    l->reals = reals;
    l->texts = texts;
    hash_texts(l, a);
    const uint64_t span = l->nint ? (uint64_t)ints[l->nint - 1] - (uint64_t)ints[0] : 0;
    if (l->nint > LIST_FEW && span < BITS_MOST && span < (uint64_t)l->nint * 4096) {
        uint64_t *bits = arena_alloc(a, (size_t)(span / 64 + 1) * 8);
        for (int i = 0; i < l->nint; i++) {
            const uint64_t at = (uint64_t)ints[i] - (uint64_t)ints[0];
            bits[at / 64] |= 1ull << (at % 64);
        }
        l->bits = bits;
    }
    size_t all = (size_t)w->nargs;
    if (w->sub) { /* (its values are kept: it does not run again) */
        const Value *vals;
        if (!ctx->subquery(ctx, w, 0, &vals, &all)) return NULL;
        for (size_t i = 0; i < all; i++) l->null = l->null || vals[i].type == VT_NULL;
    } else {
        for (int i = 0; i < w->nargs; i++) {
            Value one;
            if (!eval_quiet(ctx, w->args[i], &one)) return NULL;
            l->null = l->null || one.type == VT_NULL;
        }
    }
    l->none = all == 0;
    return x;
}

static const TreeNode *pair(Build *b, int kind, const TreeNode *l, const TreeNode *r) {
    TreeNode *n = l && r ? node_new(b, kind) : NULL;
    if (n) n->a = l, n->b = r;
    return n;
}

static const TreeNode *null_term(Build *b, int col, bool is) { return leaf(b, (NumTerm){.col = col, .op = is ? OP_EQ : OP_NE, .k = v_null()}, 0); }

/* `column IS [NOT] constant` (never NULL): the = that is false for NULL. */
static const TreeNode *is_term(Build *b, const Expr *w) {
    if (w->kind != EX_BINARY || (w->op != OP_IS && w->op != OP_ISNOT)) return NULL;
    Expr eq = *w;
    eq.op = OP_EQ;
    NumTerm t;
    if (!colcache_term(b->ctx, &eq, b->t, &t)) return NULL;
    const TreeNode *n = pair(b, TN_AND, null_term(b, t.col, false), leaf(b, t, 0));
    return w->op == OP_IS ? n : not_of(b, n);
}

/* `coalesce(column, constant) op constant`, ifnull() too. */
static const TreeNode *coalesce_term(Build *b, const Expr *w) {
    if (w->kind != EX_BINARY || w->coll || !w->b->konst || w->a->kind != EX_FUNC || w->a->nargs != 2 || !w->a->fdef || w->a->win) return NULL;
    const Expr *f = w->a, *c = f->args[0];
    if (strcmp(f->fdef->name, "coalesce") != 0 && strcmp(f->fdef->name, "ifnull") != 0) return NULL;
    if (!own_column(b, c) || c->coll || !f->args[1]->konst) return NULL;
    Value k, x;
    Expr one = *w;
    one.a = f->args[1];
    if (!eval_quiet(b->ctx, w->b, &k) || !eval_quiet(b->ctx, &one, &x)) return NULL;
    /* (the function's value has no affinity, the column has) */
    const bool text = column_cmp_aff(b->t, c) == AFF_TEXT;
    if (text ? k.type != VT_TEXT : k.type != VT_INT && k.type != VT_REAL) return NULL;
    one.a = (Expr *)c;
    NumTerm t;
    if (!colcache_term(b->ctx, &one, b->t, &t)) return NULL;
    const TreeNode *n = pair(b, TN_AND, null_term(b, t.col, false), leaf(b, t, 0));
    if (x.type == VT_NULL) return NULL;
    return value_truth(x) == 1 ? pair(b, TN_OR, null_term(b, t.col, true), n) : n;
}

static Expr *joined(Arena *a, OpKind op, const Expr *l, const Expr *r, const Expr *at) {
    Expr *e = arena_alloc(a, sizeof *e);
    *e = (Expr){.kind = EX_BINARY, .op = op, .a = (Expr *)l, .b = (Expr *)r, .off = at->off, .end = at->end};
    if (op != OP_AND && op != OP_OR) e->coll = compare_collation(l, r);
    return e;
}

Expr *row_comparison(Arena *a, const Expr *e) {
    const Expr *x = e->a, *y = e->b;
    const OpKind op = e->op;
    if (x->kind != EX_ROW || y->kind != EX_ROW || (op != OP_EQ && op != OP_NE && !(op >= OP_LT && op <= OP_GE))) return NULL;
    const OpKind first = op == OP_LE ? OP_LT : op == OP_GE ? OP_GT : op;
    Expr *all = NULL;
    for (int i = e->rown - 1; i >= 0; i--) {
        const Expr *l = x->args[i], *r = y->args[i];
        Expr *here = joined(a, all ? first : op, l, r, e);
        if (!all) all = here;
        else if (op == OP_EQ || op == OP_NE) all = joined(a, op == OP_EQ ? OP_AND : OP_OR, here, all, e);
        else all = joined(a, OP_OR, here, joined(a, OP_AND, joined(a, OP_EQ, l, r, e), all, e), e);
    }
    return all;
}

/* (a, b) IN ((1, 2), …) as (a, b) = (1, 2) OR …, NULL: more than a tree holds. */
static Expr *row_list(Arena *a, const Expr *w) {
    enum { ROWS_MOST = 8 };
    Expr *all = NULL;
    if (w->sub || w->a->kind != EX_ROW || w->nargs < 1 || w->nargs > ROWS_MOST) return NULL;
    for (int i = 0; i < w->nargs; i++) {
        for (int j = 0; j < w->rown; j++) {
            if (w->args[i]->kind != EX_ROW || !w->args[i]->args[j]->konst) return NULL;
        }
        const Expr eq = {.kind = EX_ROWCMP, .op = OP_EQ, .a = w->a, .b = w->args[i], .rown = w->rown, .off = w->off, .end = w->end};
        Expr *one = row_comparison(a, &eq);
        if (!one) return NULL;
        all = all ? joined(a, OP_OR, all, one, w) : one;
    }
    return all;
}

static const TreeNode *node_of(Build *b, const Expr *w) {
    if (w->negated && w->kind == EX_BINARY) return NULL;
    if (w->kind == EX_BINARY && (w->op == OP_AND || w->op == OP_OR)) {
        const TreeNode *l = node_of(b, w->a);
        return pair(b, w->op == OP_AND ? TN_AND : TN_OR, l, l ? node_of(b, w->b) : NULL);
    }
    if (w->kind == EX_UNARY && w->op == OP_NOT) return not_of(b, node_of(b, w->a));
    if (w->kind == EX_ROWCMP) {
        const Expr *e = row_comparison(b->ctx->arena, w);
        return e ? node_of(b, e) : NULL;
    }
    if (w->kind == EX_BETWEEN && !w->rown) {
        const int lo = w->coll_lo ? w->coll_lo : w->coll, hi = w->coll_hi ? w->coll_hi : w->coll;
        const Expr from = {.kind = EX_BINARY, .op = OP_GE, .a = w->a, .b = w->b, .coll = lo};
        const Expr to = {.kind = EX_BINARY, .op = OP_LE, .a = w->a, .b = w->c, .coll = hi};
        const TreeNode *n = pair(b, TN_AND, node_of(b, &from), node_of(b, &to));
        return n && w->negated ? not_of(b, n) : n;
    }
    if (w->kind == EX_IN && w->rown) {
        const Expr *e = row_list(b->ctx->arena, w);
        const TreeNode *n = e ? node_of(b, e) : NULL;
        return n && w->negated ? not_of(b, n) : n;
    }
    if (w->kind == EX_IN) {
        if (w->sub && in_wants_index(b->ctx, w, b->t->rows.len)) return NULL;
        const TreeNode *n = list_term(b, w);
        return n && w->negated ? not_of(b, n) : n;
    }
    if (own_column(b, w)) { /* (a truth value) */
        if (column_cmp_aff(b->t, w) == AFF_TEXT) return NULL;
        return leaf(b, (NumTerm){.col = w->col, .op = OP_NE, .k = v_int(0)}, 0);
    }
    NumTerm t;
    if (colcache_term(b->ctx, w, b->t, &t)) return leaf(b, t, 0);
    const TreeNode *n = mod_term(b, w);
    if (!n) n = is_term(b, w);
    return n ? n : coalesce_term(b, w);
}

const ColTree *coltree_of(EvalCtx *ctx, const Expr *w, const Table *t) {
    ColTree *x = arena_alloc(ctx->arena, sizeof *x);
    Build b = {ctx, t, x, 0};
    x->root = node_of(&b, w);
    return x->root ? x : NULL;
}

static bool node_key(const ColTree *x, const TreeNode *n, TermKey *k) {
    const int64_t kind[2] = {n->kind, n->mod};
    if (!key_add(k, kind, sizeof kind)) return false;
    if (n->kind == TN_TERM) return term_key(&n->t, k);
    if (n->kind != TN_LIST) return node_key(x, n->a, k) && (!n->b || node_key(x, n->b, k));
    const TreeList *l = &n->list;
    const int64_t head[6] = {x->cols[n->slot], l->nint, l->nreal, l->ntext, l->null, l->none};
    for (int i = 0; i < l->ntext; i++) {
        if (!l->texts[i].whole) return false;
        const uint64_t two[2] = {l->texts[i].a, l->texts[i].b};
        if (!key_add(k, two, sizeof two)) return false;
    }
    return key_add(k, head, sizeof head) && key_add(k, l->ints, sizeof *l->ints * (size_t)l->nint) && key_add(k, l->reals, sizeof *l->reals * (size_t)l->nreal);
}

bool coltree_key(const ColTree *x, TermKey *k) { return node_key(x, x->root, k); }

/* ---- one row ---- */

enum { ROW_NULL = 2 }; /* (beside 1, 0 and -1, undecided) */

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

static Value number_at(uint8_t kind, int64_t iv) {
    if (kind == 1) return v_int(iv);
    double d;
    memcpy(&d, &iv, sizeof d);
    return v_real(d);
}

static int term_at(const TreeNode *n, const ColCache *c, size_t i) {
    const NumTerm *t = &n->t;
    const uint8_t k = c->kind[i];
    if (t->k.type == VT_NULL) return k == CC_UNKNOWN ? -1 : (k == 0) == (t->op == OP_EQ);
    if (k == 0) return ROW_NULL;
    if (n->mod) return k == 1 ? op_holds(t->op, value_compare(v_int(c->iv[i] % n->mod), t->k)) : -1;
    if (t->k.type == VT_TEXT) {
        if (k != 4) return -1;
        if (t->op == OP_EQ || t->op == OP_NE) {
            const int same = text_equals(c, i, &t->key);
            return same < 0 ? -1 : same == (t->op == OP_EQ);
        }
        const int side = text_against(c, i, &t->key);
        return side == 2 ? -1 : op_holds(t->op, side);
    }
    return k >= 3 ? -1 : op_holds(t->op, value_compare(number_at(k, c->iv[i]), t->k));
}

static bool has_int(const TreeList *l, int64_t x) {
    if (!l->nint || x < l->ints[0] || x > l->ints[l->nint - 1]) return false;
    if (l->bits) {
        const uint64_t at = (uint64_t)x - (uint64_t)l->ints[0];
        return l->bits[at / 64] >> (at % 64) & 1;
    }
    int lo = 0, hi = l->nint;
    while (hi - lo > 1) {
        const int mid = (lo + hi) / 2;
        if (l->ints[mid] <= x) lo = mid;
        else hi = mid;
    }
    return l->ints[lo] == x;
}

static int list_at(const TreeNode *n, const ColCache *c, size_t i) {
    const TreeList *l = &n->list;
    const uint8_t k = c->kind[i];
    if (l->none) return 0;
    if (k == 0) return ROW_NULL;
    if (k == 3 || k == CC_UNKNOWN) return -1;
    if (k == 4) {
        const TextKey x = {.a = (uint64_t)c->iv[i], .b = c->i2 ? (uint64_t)c->i2[i] : 0, .h = c->i2 ? c->th[i] : 0};
        int lo = 0, hi = l->ntext;
        if (l->hash_bits) {
            const uint64_t at = key_hash_bits(x.a, x.b, l->hash_bits);
            if (!(l->hashed[c->i2 != NULL][at / 64] >> (at % 64) & 1)) return l->null ? ROW_NULL : 0;
        }
        while (lo < hi) {
            const int mid = (lo + hi) / 2;
            if (by_key(&l->texts[mid], &x) < 0) lo = mid + 1;
            else hi = mid;
        }
        const int same = lo < l->ntext ? text_equals(c, i, &l->texts[lo]) : 0;
        if (same) return same;
    } else {
        const Value v = number_at(k, c->iv[i]);
        int64_t x;
        if (whole_number(v, &x)) {
            if (has_int(l, x)) return 1;
        } else {
            for (int j = 0; j < l->nreal && l->reals[j] <= v.u.r; j++) {
                if (l->reals[j] == v.u.r) return 1;
            }
        }
    }
    return l->null ? ROW_NULL : 0;
}

static int node_at(const TreeNode *n, ColCache *const *cs, size_t i) {
    if (n->kind == TN_TERM) return term_at(n, cs[n->slot], i);
    if (n->kind == TN_LIST) return list_at(n, cs[n->slot], i);
    const int a = node_at(n->a, cs, i);
    if (n->kind == TN_NOT) return a == 0 || a == 1 ? !a : a;
    const int ends = n->kind == TN_OR; /* (what either side alone decides) */
    if (a == ends) return ends;
    const int b = node_at(n->b, cs, i);
    if (b == ends) return ends;
    return a == -1 || b == -1 ? -1 : a == ROW_NULL || b == ROW_NULL ? ROW_NULL : !ends;
}

int coltree_at(const ColTree *x, ColCache *const *cs, size_t i, bool nulls) {
    const int r = node_at(x->root, cs, i);
    return r == ROW_NULL ? (nulls ? -1 : 0) : r;
}

/* ---- a block of rows ---- */

/* For each row: 1 where the condition is true, false, undecided (at most
 * one of them; none: NULL). */
typedef struct Masks {
    uint8_t t[CC_B], f[CC_B], u[CC_B];
} Masks;

#define EACH(type, op)                                                             \
    {                                                                             \
        const type *restrict p = v;                                               \
        for (size_t i = 0; i < n; i++) m->t[i] = p[i] op k;                       \
        for (size_t i = 0; i < n; i++) m->f[i] = m->t[i] ^ 1;                     \
        break;                                                                    \
    }
#define EACH_OP(type)                                                             \
    switch (op) {                                                                 \
    case OP_EQ: EACH(type, ==)                                                    \
    case OP_NE: EACH(type, !=)                                                    \
    case OP_LT: EACH(type, <)                                                     \
    case OP_LE: EACH(type, <=)                                                    \
    case OP_GT: EACH(type, >)                                                     \
    default: EACH(type, >=)                                                       \
    }

/* n integers, or reals, against k: all of them have a value. */
INLINE void ints_against(const int64_t *v, size_t n, OpKind op, int64_t k, Masks *restrict m) { EACH_OP(int64_t) }
INLINE void shorts_against(const int16_t *v, size_t n, OpKind op, int16_t k, Masks *restrict m) { EACH_OP(int16_t) }
INLINE void bytes_against(const int8_t *v, size_t n, OpKind op, int8_t k, Masks *restrict m) { EACH_OP(int8_t) }
#undef EACH
#define EACH(type, op)                                                             \
    {                                                                             \
        for (size_t i = 0; i < n; i++) {                                          \
            type x;                                                               \
            memcpy(&x, v + i, sizeof x);                                          \
            m->t[i] = x op k;                                                     \
        }                                                                         \
        for (size_t i = 0; i < n; i++) m->f[i] = m->t[i] ^ 1;                     \
        break;                                                                    \
    }
INLINE void reals_against(const int64_t *v, size_t n, OpKind op, double k, Masks *restrict m) { EACH_OP(double) }

/* Only rows of this kind count; NULLs are neither, others undecided. */
INLINE void only_kind(const uint8_t *restrict kind, size_t n, uint8_t want, Masks *restrict m) {
    for (size_t i = 0; i < n; i++) {
        const uint8_t is = kind[i] == want;
        m->t[i] &= is;
        m->f[i] &= is;
        m->u[i] = (uint8_t)((kind[i] != 0) & (is ^ 1));
    }
}

INLINE void texts_against(const uint8_t *restrict kind, const uint64_t *restrict v, const uint64_t *restrict w, const uint32_t *restrict h, size_t n, const NumTerm *t, bool exact, Masks *restrict m) {
    const uint8_t less = op_holds(t->op, -1), more = op_holds(t->op, 1), same = exact && op_holds(t->op, 0), open = !exact;
    const uint64_t a = t->key.a, b = t->key.b;
    for (size_t i = 0; i < n; i++) {
        const uint64_t x = w ? w[i] : b;
        const uint8_t text = kind[i] == 4, eq = (v[i] == a) & (x == b) & (!h || h[i] == t->key.h), lt = (v[i] < a) | ((v[i] == a) & (x < b)), gt = (lt | eq) ^ 1;
        const uint8_t yes = (uint8_t)((lt & less) | (gt & more) | (eq & same)), left = eq & open;
        m->t[i] = text & yes;
        m->u[i] = (uint8_t)((text & left) | ((kind[i] != 0) & (text ^ 1)));
        m->f[i] = (uint8_t)(text & (yes ^ 1) & (left ^ 1));
    }
}

/* k as a number that columns of integers (of reals) are compared with
 * exactly. */
static bool as_int(Value k, int64_t *x) { return k.type == VT_INT && (*x = k.u.i, true); }
static bool as_real(Value k, double *x) {
    if (k.type == VT_REAL) return *x = k.u.r, true;
    return k.type == VT_INT && k.u.i <= 1ll << 53 && k.u.i >= -(1ll << 53) && (*x = (double)k.u.i, true);
}

/* Row by row, those whose kind is `kind` (0: all). */
static void rows_one_by_one(const TreeNode *n, const ColCache *c, size_t lo, size_t rows, uint8_t kind, Masks *m) {
    for (size_t i = 0; i < rows; i++) {
        if (kind && c->kind[lo + i] != kind) continue;
        const int r = n->kind == TN_TERM ? term_at(n, c, lo + i) : list_at(n, c, lo + i);
        m->t[i] = r == 1;
        m->f[i] = r == 0;
        m->u[i] = r == -1;
    }
}

INLINE void remainders(const int64_t *restrict v, size_t n, int64_t by, int64_t *restrict out) {
    if (by < 1 << 30) {
        /* (the quotient as a double: exact enough for 32 bits, and quicker than dividing) */
        const double one = 1.0 / (double)by;
        bool small = true;
        for (size_t i = 0; i < n; i++) small &= v[i] > -(1 << 30) && v[i] < 1 << 30;
        if (small) {
            for (size_t i = 0; i < n; i++) {
                const int32_t x = (int32_t)v[i], b = (int32_t)by;
                int32_t r = x - (int32_t)((double)x * one) * b; /* (off by one quotient at most) */
                r += r <= -b ? b : 0;
                r -= r >= b ? b : 0;
                r += x >= 0 && r < 0 ? b : 0;
                r -= x < 0 && r > 0 ? b : 0;
                out[i] = r;
            }
            return;
        }
    }
    for (size_t i = 0; i < n; i++) out[i] = v[i] % by;
}

INLINE void term_block(const TreeNode *n, const ColCache *c, size_t lo, size_t rows, Masks *m) {
    const NumTerm *t = &n->t;
    const size_t b = lo / CC_B;
    const uint8_t *kind = c->kind + lo;
    const int64_t *iv = c->iv + lo;
    const bool ints = c->bnonint[b] == 0;
    int64_t k = 0;
    double r = 0;
    if (t->k.type == VT_NULL) {
        const uint8_t is = t->op == OP_EQ;
        for (size_t i = 0; i < rows; i++) {
            const uint8_t open = kind[i] == CC_UNKNOWN;
            m->t[i] = (uint8_t)(((kind[i] == 0) ^ is ^ 1) & (open ^ 1));
            m->f[i] = (uint8_t)((m->t[i] | open) ^ 1);
            m->u[i] = open;
        }
    } else if (t->k.type == VT_TEXT) {
        const uint64_t *second = c->i2 ? (const uint64_t *)c->i2 + lo : NULL;
        if (second && (t->op == OP_EQ || t->op == OP_NE)) texts_against(kind, (const uint64_t *)iv, second, c->th + lo, rows, t, t->key.whole, m);
        else texts_against(kind, (const uint64_t *)iv, second, NULL, rows, t, texts_exact(c, &t->key), m);
    } else if (n->mod && as_int(t->k, &k)) {
        int64_t rest[CC_B];
        remainders(iv, rows, n->mod, rest);
        ints_against(rest, rows, t->op, k, m);
        only_kind(kind, rows, 1, m);
    } else if (!n->mod && ints && as_int(t->k, &k)) {
        memset(m->u, 0, rows);
        if (c->bsmall[b] && k >= INT8_MIN && k <= INT8_MAX) bytes_against(c->i8 + lo, rows, t->op, (int8_t)k, m);
        else if (c->bmed[b] && k >= INT16_MIN && k <= INT16_MAX) shorts_against(c->i16 + lo, rows, t->op, (int16_t)k, m);
        else ints_against(iv, rows, t->op, k, m);
    } else if (!n->mod && kind[0] == 2 && as_real(t->k, &r)) {
        reals_against(iv, rows, t->op, r, m);
        only_kind(kind, rows, 2, m);
        if (memchr(kind, 1, rows)) rows_one_by_one(n, c, lo, rows, 1, m);
    } else if (!n->mod && as_int(t->k, &k)) {
        ints_against(iv, rows, t->op, k, m);
        only_kind(kind, rows, 1, m);
        if (memchr(kind, 2, rows)) rows_one_by_one(n, c, lo, rows, 2, m);
    } else {
        rows_one_by_one(n, c, lo, rows, 0, m);
    }
}

/* Which of n integers (kind 1; all: they are all of it) the list has. */
INLINE void ints_listed(const TreeList *l, const uint8_t *restrict kind, const int64_t *restrict iv, const int16_t *restrict shorts, bool all, size_t n, uint8_t *restrict yes) {
    memset(yes, 0, n);
    if (l->bits) {
        const uint64_t least = (uint64_t)l->ints[0], span = (uint64_t)l->ints[l->nint - 1] - least;
        for (size_t i = 0; i < n; i++) {
            const uint64_t at = (uint64_t)iv[i] - least;
            yes[i] = at <= span && (l->bits[at / 64] >> (at % 64) & 1);
        }
    } else if (l->nint <= LIST_FEW) {
        for (int j = 0; j < l->nint; j++) {
            const int64_t x = l->ints[j];
            if (shorts && x >= INT16_MIN && x <= INT16_MAX) {
                const int16_t k = (int16_t)x;
                for (size_t i = 0; i < n; i++) yes[i] |= shorts[i] == k;
            } else if (!shorts) {
                for (size_t i = 0; i < n; i++) yes[i] |= iv[i] == x;
            }
        }
    } else {
        for (size_t i = 0; i < n; i++) yes[i] = has_int(l, iv[i]);
    }
    for (size_t i = 0; i < n && !all; i++) yes[i] &= kind[i] == 1;
}

INLINE void reals_listed(const double *k, int nk, const uint8_t *restrict kind, const int64_t *restrict iv, size_t n, uint8_t *restrict yes) {
    memset(yes, 0, n);
    for (int j = 0; j < nk; j++) {
        const double x = k[j];
        for (size_t i = 0; i < n; i++) {
            double v;
            memcpy(&v, iv + i, sizeof v);
            yes[i] |= v == x;
        }
    }
    for (size_t i = 0; i < n; i++) yes[i] &= kind[i] == 2;
}

/* Which texts the list has: in t those it has, in u those to be looked at. */
INLINE void texts_listed(const TreeList *l, const ColCache *c, size_t lo, size_t n, Masks *m) {
    const uint64_t *restrict v = (const uint64_t *)c->iv + lo, *restrict w = c->i2 ? (const uint64_t *)c->i2 + lo : NULL;
    const uint32_t *restrict h = c->i2 ? c->th + lo : NULL;
    memset(m->t, 0, n);
    memset(m->u, 0, n);
    for (int j = 0; j < l->ntext; j++) {
        const uint64_t a = l->texts[j].a, b = l->texts[j].b;
        const uint32_t also = l->texts[j].h;
        uint8_t *restrict to = (w ? l->texts[j].whole : texts_exact(c, &l->texts[j])) ? m->t : m->u;
        if (w) {
            for (size_t i = 0; i < n; i++) to[i] |= (v[i] == a) & (w[i] == b) & (h[i] == also);
        } else {
            for (size_t i = 0; i < n; i++) to[i] |= v[i] == a;
        }
    }
    const uint8_t *restrict kind = c->kind + lo;
    for (size_t i = 0; i < n; i++) m->t[i] &= kind[i] == 4;
    for (size_t i = 0; i < n; i++) m->u[i] &= kind[i] == 4;
}

INLINE void list_block(const TreeNode *n, const ColCache *c, size_t lo, size_t rows, Masks *m) {
    const TreeList *l = &n->list;
    const uint8_t *restrict kind = c->kind + lo;
    const int64_t *restrict iv = c->iv + lo;
    const size_t b = lo / CC_B;
    const uint8_t rest = !l->null; /* (one that is none of them: false, or NULL) */
    double reals[LIST_FEW];
    int nreal = 0;
    size_t first = 0;
    while (first < rows && kind[first] == 0) first++;
    uint8_t main = first < rows ? kind[first] : 1; /* the kind of most values: all rows at once, others one by one */
    if (main == 2 && l->nint + l->nreal <= LIST_FEW) {
        for (int j = 0; j < l->nreal; j++) reals[nreal++] = l->reals[j];
        for (int j = 0; j < l->nint && main; j++) main = as_real(v_int(l->ints[j]), &reals[nreal++]) ? 2 : 0;
    } else if (main == 2 || (main == 4 && l->ntext > LIST_FEW) || main == 3 || main == CC_UNKNOWN) {
        main = 0;
    }
    if (l->none || !main) {
        rows_one_by_one(n, c, lo, rows, 0, m);
        return;
    }
    if (main == 4) {
        texts_listed(l, c, lo, rows, m);
    } else {
        memset(m->u, 0, rows);
        if (main == 1) ints_listed(l, kind, iv, c->bmed[b] ? c->i16 + lo : NULL, c->bnonint[b] == 0, rows, m->t);
        else reals_listed(reals, nreal, kind, iv, rows, m->t);
    }
    if (main == 1 && c->bnonint[b] == 0) {
        for (size_t i = 0; i < rows; i++) m->f[i] = (m->t[i] ^ 1) & rest;
        return;
    }
    uint8_t others = 0;
    for (size_t i = 0; i < rows; i++) m->f[i] = (uint8_t)((m->t[i] ^ 1) & (m->u[i] ^ 1) & (kind[i] == main) & rest);
    for (size_t i = 0; i < rows; i++) others |= (kind[i] != 0) & (kind[i] != main);
    for (uint8_t k = 1; others && k <= CC_UNKNOWN; k++) {
        if (k != main) rows_one_by_one(n, c, lo, rows, k, m);
    }
}

_Static_assert(sizeof((ColTest *)0)->of / sizeof(struct ColCache *) == TREE_COLS, "ColTest.of holds a tree's columns");

typedef void (*LeafFn)(const TreeNode *n, const ColCache *c, size_t lo, size_t rows, Masks *m);
static void leaf_plain(const TreeNode *n, const ColCache *c, size_t lo, size_t rows, Masks *m) {
    if (n->kind == TN_TERM) term_block(n, c, lo, rows, m);
    else list_block(n, c, lo, rows, m);
}
#ifdef HAVE_X86
AVX2 static void leaf_avx2(const TreeNode *n, const ColCache *c, size_t lo, size_t rows, Masks *m) {
    if (n->kind == TN_TERM) term_block(n, c, lo, rows, m);
    else list_block(n, c, lo, rows, m);
}
AVX512 static void leaf_avx512(const TreeNode *n, const ColCache *c, size_t lo, size_t rows, Masks *m) {
    if (n->kind == TN_TERM) term_block(n, c, lo, rows, m);
    else list_block(n, c, lo, rows, m);
}
static bool has_avx512(void) { return __builtin_cpu_supports("avx512f") && __builtin_cpu_supports("avx512bw") && __builtin_cpu_supports("avx512vl") && __builtin_cpu_supports("avx512dq"); }
static LeafFn leaf_fn(void) {
    if (has_avx512()) return leaf_avx512;
    return __builtin_cpu_supports("avx2") ? leaf_avx2 : leaf_plain;
}
#else
static LeafFn leaf_fn(void) { return leaf_plain; }
#endif

static void node_block(const TreeNode *n, ColCache *const *cs, size_t lo, size_t rows, LeafFn fn, Masks *restrict m) {
    if (n->kind == TN_TERM || n->kind == TN_LIST) {
        fn(n, cs[n->slot], lo, rows, m);
        return;
    }
    node_block(n->a, cs, lo, rows, fn, m);
    if (n->kind == TN_NOT) {
        for (size_t i = 0; i < rows; i++) {
            const uint8_t t = m->t[i];
            m->t[i] = m->f[i];
            m->f[i] = t;
        }
        return;
    }
    Masks other;
    node_block(n->b, cs, lo, rows, fn, &other);
    const Masks *restrict o = &other;
    if (n->kind == TN_AND) {
        for (size_t i = 0; i < rows; i++) m->t[i] &= o->t[i];
        for (size_t i = 0; i < rows; i++) m->f[i] |= o->f[i];
        for (size_t i = 0; i < rows; i++) m->u[i] = (uint8_t)((m->u[i] | o->u[i]) & (m->f[i] ^ 1));
    } else {
        for (size_t i = 0; i < rows; i++) m->t[i] |= o->t[i];
        for (size_t i = 0; i < rows; i++) m->f[i] &= o->f[i];
        for (size_t i = 0; i < rows; i++) m->u[i] = (uint8_t)((m->u[i] | o->u[i]) & (m->t[i] ^ 1));
    }
}

/* The rows lo … that are true or undecided. */
typedef size_t (*PickFn)(const Masks *m, size_t lo, size_t rows, uint32_t *out);
INLINE size_t pick_from(const Masks *m, size_t from, size_t lo, size_t rows, uint32_t *out) {
    size_t o = 0;
    for (size_t at = from; at < rows; at += 8) {
        uint64_t t = 0, u = 0;
        const size_t n = rows - at < 8 ? rows - at : 8;
        memcpy(&t, m->t + at, n);
        memcpy(&u, m->u + at, n);
        if (!(t | u)) continue;
        for (size_t i = at; i < at + n; i++) {
            out[o] = (uint32_t)(lo + i) | (m->u[i] ? CC_UNDECIDED : 0);
            o += m->t[i] | m->u[i];
        }
    }
    return o;
}
static size_t pick_plain(const Masks *m, size_t lo, size_t rows, uint32_t *out) { return pick_from(m, 0, lo, rows, out); }
#ifdef HAVE_X86
AVX512 static size_t pick_avx512(const Masks *m, size_t lo, size_t rows, uint32_t *out) {
    const __m512i step = _mm512_set1_epi32(16), flag = _mm512_set1_epi32((int)CC_UNDECIDED);
    __m512i at = _mm512_add_epi32(_mm512_set1_epi32((int)lo), _mm512_setr_epi32(0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15));
    size_t o = 0, i = 0;
    for (; i + 16 <= rows; i += 16, at = _mm512_add_epi32(at, step)) {
        const __m128i t = _mm_loadu_si128((const __m128i *)(m->t + i)), u = _mm_loadu_si128((const __m128i *)(m->u + i));
        const __mmask16 open = _mm_test_epi8_mask(u, u), any = open | _mm_test_epi8_mask(t, t);
        if (!any) continue;
        _mm512_storeu_si512(out + o, _mm512_maskz_compress_epi32(any, _mm512_mask_or_epi32(at, open, at, flag)));
        o += (size_t)__builtin_popcount(any);
    }
    return o + pick_from(m, i, lo, rows, out + o);
}
static PickFn pick_fn(void) { return has_avx512() ? pick_avx512 : pick_plain; }
#else
static PickFn pick_fn(void) { return pick_plain; }
#endif

size_t coltree_filter(const ColTree *x, ColCache *const *cs, size_t lo, size_t hi, bool nulls, uint32_t *out) {
    Masks m;
    const size_t rows = hi - lo;
    node_block(x->root, cs, lo, rows, leaf_fn(), &m);
    if (nulls) { /* (neither true nor false: to be looked at) */
        for (size_t i = 0; i < rows; i++) m.u[i] = (uint8_t)((m.t[i] | m.f[i]) ^ 1);
    }
    return pick_fn()(&m, lo, rows, out);
}

bool coltree_masks(const ColTree *x, ColCache *const *cs, size_t lo, size_t rows, uint8_t *yes, uint8_t *no, uint8_t *open) {
    Masks m;
    node_block(x->root, cs, lo, rows, leaf_fn(), &m);
    memcpy(yes, m.t, rows);
    memcpy(no, m.f, rows);
    memcpy(open, m.u, rows);
    uint8_t any = 0;
    for (size_t i = 0; i < rows; i++) any |= m.u[i];
    return !any;
}
