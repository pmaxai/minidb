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
#define AVX2 __attribute__((target("avx2")))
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
    const uint64_t *texts;  /* the prefixes, ascending */
    const bool *whole;      /* … which are all of their text */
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

static bool own_column(const Build *b, const Expr *e) { return e->kind == EX_COLUMN && e->depth == 0 && e->col >= 0 && e->col < b->t->ncols; }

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
typedef struct Prefix {
    uint64_t p;
    bool whole;
} Prefix;
static int by_prefix(const void *a, const void *b) {
    const uint64_t x = ((const Prefix *)a)->p, y = ((const Prefix *)b)->p;
    return (x > y) - (x < y);
}

/* v is an integer, as an INTEGER or a REAL without a fraction. */
static bool whole_number(Value v, int64_t *i) {
    if (v.type == VT_INT) return *i = v.u.i, true;
    if (!(v.u.r >= -9223372036854775808.0 && v.u.r < 9223372036854775808.0) || v.u.r != trunc(v.u.r)) return false;
    return *i = (int64_t)v.u.r, true;
}

static const TreeNode *list_term(Build *b, const Expr *w) {
    EvalCtx *ctx = b->ctx;
    Arena *a = ctx->arena;
    if (!own_column(b, w->a) || w->coll || w->rown) return NULL;
    Value *v;
    int n;
    if (!narrow_in_list(ctx, w, col_cmp_aff(b->t, w->a->col), INT32_MAX / 2, &v, &n)) return NULL;
    const int slot = slot_of(b, w->a->col);
    TreeNode *x = slot < 0 ? NULL : node_new(b, TN_LIST);
    if (!x) return NULL;
    x->slot = slot;
    TreeList *l = &x->list;
    int64_t *ints = arena_alloc_raw(a, sizeof *ints * ((size_t)n + 1));
    double *reals = arena_alloc_raw(a, sizeof *reals * ((size_t)n + 1));
    Prefix *texts = arena_alloc_raw(a, sizeof *texts * ((size_t)n + 1));
    for (int i = 0; i < n; i++) {
        if (v[i].type == VT_INT || v[i].type == VT_REAL) {
            if (whole_number(v[i], &ints[l->nint])) l->nint++;
            else reals[l->nreal++] = v[i].u.r;
        } else if (v[i].type == VT_TEXT) {
            texts[l->ntext++] = (Prefix){text_prefix(v[i].u.s, v[i].n), text_whole(v[i].u.s, v[i].n)};
        } /* (others: the copies leave such values undecided) */
    }
    ints_sort(ints, (size_t)l->nint);
    qsort(reals, (size_t)l->nreal, sizeof *reals, by_real);
    qsort(texts, (size_t)l->ntext, sizeof *texts, by_prefix);
    uint64_t *p = arena_alloc_raw(a, sizeof *p * ((size_t)l->ntext + 1));
    bool *whole = arena_alloc_raw(a, (size_t)l->ntext + 1);
    int m = 0;
    for (int i = 0; i < l->ntext; i++) { /* (each once; one that is not whole leaves its prefix undecided) */
        if (m && p[m - 1] == texts[i].p) {
            whole[m - 1] = whole[m - 1] && texts[i].whole;
            continue;
        }
        p[m] = texts[i].p;
        whole[m++] = texts[i].whole;
    }
    l->ntext = m;
    l->ints = ints;
    l->reals = reals;
    l->texts = p;
    l->whole = whole;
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
    const bool text = col_cmp_aff(b->t, c->col) == AFF_TEXT;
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
    if (w->kind == EX_IN) {
        if (w->sub && in_wants_index(b->ctx, w, b->t->rows.len)) return NULL;
        const TreeNode *n = list_term(b, w);
        return n && w->negated ? not_of(b, n) : n;
    }
    if (own_column(b, w)) { /* (a truth value) */
        if (col_cmp_aff(b->t, w->col) == AFF_TEXT) return NULL;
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
    if (t->k.type == VT_NULL) return (k == 0) == (t->op == OP_EQ);
    if (k == 0) return ROW_NULL;
    if (n->mod) return k == 1 ? op_holds(t->op, value_compare(v_int(c->iv[i] % n->mod), t->k)) : -1;
    if (t->k.type == VT_TEXT) {
        if (k != 4) return -1;
        const uint64_t p = (uint64_t)c->iv[i];
        if (p != t->prefix) return op_holds(t->op, p < t->prefix ? -1 : 1);
        return t->whole && !has_long_text(c) ? op_holds(t->op, 0) : -1;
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
    if (k == 3) return -1;
    if (k == 4) {
        const uint64_t p = (uint64_t)c->iv[i];
        int lo = 0, hi = l->ntext;
        while (lo < hi) {
            const int mid = (lo + hi) / 2;
            if (l->texts[mid] < p) lo = mid + 1;
            else hi = mid;
        }
        if (lo < l->ntext && l->texts[lo] == p) return l->whole[lo] && !has_long_text(c) ? 1 : -1;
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

INLINE void texts_against(const uint8_t *restrict kind, const uint64_t *restrict v, size_t n, const NumTerm *t, bool exact, Masks *restrict m) {
    const uint8_t less = op_holds(t->op, -1), more = op_holds(t->op, 1), same = exact && op_holds(t->op, 0), open = !exact;
    const uint64_t k = t->prefix;
    for (size_t i = 0; i < n; i++) {
        const uint8_t text = kind[i] == 4, lt = v[i] < k, eq = v[i] == k, gt = v[i] > k;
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
            m->t[i] = (uint8_t)((kind[i] == 0) ^ is ^ 1);
            m->f[i] = m->t[i] ^ 1;
            m->u[i] = 0;
        }
    } else if (t->k.type == VT_TEXT) {
        texts_against(kind, (const uint64_t *)iv, rows, t, t->whole && !has_long_text(c), m);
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

INLINE void list_block(const TreeNode *n, const ColCache *c, size_t lo, size_t rows, Masks *m) {
    const TreeList *l = &n->list;
    const uint8_t *restrict kind = c->kind + lo;
    const int64_t *restrict iv = c->iv + lo;
    const bool ints = c->bnonint[lo / CC_B] == 0;
    const uint8_t rest = !l->null; /* (one that is none of them: false, or NULL) */
    if (l->none || !(ints || kind[0] == 4)) {
        rows_one_by_one(n, c, lo, rows, 0, m);
        return;
    }
    if (ints) {
        memset(m->t, 0, rows);
        memset(m->u, 0, rows);
        if (l->bits) {
            const uint64_t least = (uint64_t)l->ints[0], span = (uint64_t)l->ints[l->nint - 1] - least;
            for (size_t i = 0; i < rows; i++) {
                const uint64_t at = (uint64_t)iv[i] - least;
                m->t[i] = at <= span && (l->bits[at / 64] >> (at % 64) & 1);
            }
        } else if (l->nint <= LIST_FEW) {
            const bool shorts = c->bmed[lo / CC_B];
            for (int j = 0; j < l->nint; j++) {
                const int64_t x = l->ints[j];
                if (shorts && x >= INT16_MIN && x <= INT16_MAX) {
                    const int16_t *restrict v = c->i16 + lo, k = (int16_t)x;
                    for (size_t i = 0; i < rows; i++) m->t[i] |= v[i] == k;
                } else if (!shorts) {
                    for (size_t i = 0; i < rows; i++) m->t[i] |= iv[i] == x;
                }
            }
        } else {
            for (size_t i = 0; i < rows; i++) m->t[i] = has_int(l, iv[i]);
        }
        for (size_t i = 0; i < rows; i++) m->f[i] = (m->t[i] ^ 1) & rest;
        return;
    }
    if (l->ntext > LIST_FEW) {
        rows_one_by_one(n, c, lo, rows, 0, m);
        return;
    }
    memset(m->t, 0, rows);
    memset(m->u, 0, rows);
    const bool longer = has_long_text(c);
    for (int j = 0; j < l->ntext; j++) {
        const uint64_t p = l->texts[j];
        uint8_t *restrict to = l->whole[j] && !longer ? m->t : m->u;
        for (size_t i = 0; i < rows; i++) to[i] |= (uint64_t)iv[i] == p;
    }
    bool others = false;
    for (size_t i = 0; i < rows; i++) {
        const uint8_t is = kind[i] == 4;
        m->t[i] &= is;
        m->u[i] &= is;
        m->f[i] = (uint8_t)((m->t[i] ^ 1) & (m->u[i] ^ 1) & is & rest);
        others |= (kind[i] != 0) & (is ^ 1);
    }
    for (uint8_t k = 1; others && k < 4; k++) rows_one_by_one(n, c, lo, rows, k, m);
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
static LeafFn leaf_fn(void) { return __builtin_cpu_supports("avx2") ? leaf_avx2 : leaf_plain; }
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

size_t coltree_filter(const ColTree *x, ColCache *const *cs, size_t lo, size_t hi, bool nulls, uint32_t *out) {
    Masks m;
    const size_t rows = hi - lo;
    node_block(x->root, cs, lo, rows, leaf_fn(), &m);
    if (nulls) { /* (neither true nor false: to be looked at) */
        for (size_t i = 0; i < rows; i++) m.u[i] = (uint8_t)((m.t[i] | m.f[i]) ^ 1);
    }
    size_t o = 0;
    for (size_t at = 0; at < rows; at += 8) {
        uint64_t t = 0, u = 0;
        const size_t n = rows - at < 8 ? rows - at : 8;
        memcpy(&t, m.t + at, n);
        memcpy(&u, m.u + at, n);
        if (!(t | u)) continue;
        for (size_t i = at; i < at + n; i++) {
            out[o] = (uint32_t)(lo + i) | (m.u[i] ? CC_UNDECIDED : 0);
            o += m.t[i] | m.u[i];
        }
    }
    return o;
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
