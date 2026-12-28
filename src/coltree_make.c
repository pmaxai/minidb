/* Conditions of several terms as trees: see coltree.h. */
#include "coltree_int.h"
#include "eval.h"
#include "functions.h"
#include "narrow_int.h"
#include "colset.h"
#include "select_int.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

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

static int by_real(const void *a, const void *b) {
    const double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

/* The list of a subquery's values, which stay for the statement: made once,
 * not for each run of the query around that asks for it. */
typedef struct ListedSet {
    const Value *of; /* Select.cache then */
    int aff;
    TreeList list;
} ListedSet;

static const TreeNode *list_term(Build *b, const Expr *w) {
    EvalCtx *ctx = b->ctx;
    if (!own_column(b, w->a) || w->coll || w->rown) return NULL;
    Select *sub = w->sub && !w->sub->correlated ? w->sub : NULL;
    const int aff = column_cmp_aff(b->t, w->a);
    if (sub && sub->cached && sub->listed && sub->listed->of == sub->cache && sub->listed->aff == aff) {
        const int slot = slot_of(b, w->a->col);
        TreeNode *x = slot < 0 ? NULL : node_new(b, TN_LIST);
        if (x) x->slot = slot, x->list = sub->listed->list;
        return x;
    }
    Arena *a = sub ? eval_kept(ctx) : ctx->arena;
    Value *v;
    int n;
    if (!narrow_in_list(ctx, w, aff, INT32_MAX / 2, &v, &n)) return NULL;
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
    if (sub && sub->cached) {
        sub->listed = arena_alloc(a, sizeof *sub->listed);
        *sub->listed = (ListedSet){sub->cache, aff, *l};
    }
    return x;
}

/* The column x IN the values of t's column `in` where rest holds, by the bits
 * of these. */
static TreeNode *set_term(Build *b, const Expr *x, Select *sub, Table *t, const Expr *in, const Expr *rest) {
    const int col = in->col < 0 ? t->ipk : in->col;
    if (in->kind != EX_COLUMN || in->depth || col < 0 || col >= t->ncols || column_cmp_aff(b->t, x) < AFF_NUMERIC || in->aff < AFF_NUMERIC) return NULL;
    TreeList l;
    if (!colset_list(b->ctx, sub, t, col, rest, b->t->rows.len, &l)) return NULL;
    const int slot = slot_of(b, x->col);
    TreeNode *n = slot < 0 ? NULL : node_new(b, TN_LIST);
    if (n) n->slot = slot, n->list = l;
    return n;
}

/* column IN (SELECT a column FROM one table WHERE …). */
static const TreeNode *in_column(Build *b, const Expr *w) {
    Table *t;
    const Expr *in = own_column(b, w->a) ? colset_in(b->ctx, w, &t) : NULL;
    return in ? set_term(b, w->a, w->sub, t, in, w->sub->where) : NULL;
}

static const TreeNode *pair(Build *b, int kind, const TreeNode *l, const TreeNode *r) {
    TreeNode *n = l && r ? node_new(b, kind) : NULL;
    if (n) n->a = l, n->b = r;
    return n;
}

static const TreeNode *null_term(Build *b, int col, bool is) { return leaf(b, (NumTerm){.col = col, .op = is ? OP_EQ : OP_NE, .k = v_null()}, 0); }

/* e counts all rows: none of its values is NULL. */
static bool counts_all(const Expr *e, const Table *t, const Expr *key) {
    const AggKind kind = e ? aggregate_kind(e) : AGG_NONE;
    if (kind == AGG_COUNT_STAR && !e->agg_filter) return true;
    if (kind != AGG_COUNT || e->agg_filter || e->nargs != 1) return false;
    const Expr *x = e->args[0];
    if (x->kind == EX_LITERAL) return x->lit.type != VT_NULL;
    return x->kind == EX_COLUMN && !x->depth && (x->col < 0 || x->col == t->ipk || x->col == key->col || (x->col < t->ncols && t->cols[x->col].not_null));
}

/* There is a row in the one table of w's subquery whose column is equal to one
 * of ours (AND …): never NULL. counted: the subquery counts them (its result
 * for each row of ours). */
static const TreeNode *exists_term(Build *b, const Expr *w, bool counted) {
    EvalCtx *ctx = b->ctx;
    const SourceList *sl = ctx->scope;
    Select *sub = w->sub;
    SubKey k;
    if (!sl || sl->n != 1 || sl->src[0].t != b->t || sl->src[0].base || !ctx->sel || ctx->sel->of_star || (!sub->ran && !check_unrun(ctx, (Expr *)w))) return NULL;
    if (!sub->correlated || sub->no_memo || sub->nouter != 1 || sub->nfrom != 1 || !sub_key(ctx, sub, &k) || k.coll) return NULL;
    Table *t = sub_table(ctx, sub, 0);
    if (!colset_may(ctx, sub, t)) return NULL;
    for (int i = 0; i < sub->ncols; i++) {
        const Expr *e = sub->cols[i].e;
        if (counted ? !counts_all(e, t, k.in) : !e || has_aggregate(e)) return NULL; /* (EXISTS of an aggregate: one row whatever WHERE says) */
    }
    Expr x = *k.out;
    x.depth = 0;
    if (x.col < 0) x.col = b->t->ipk;
    TreeNode *list = own_column(b, &x) ? set_term(b, &x, sub, t, k.in, k.rest) : NULL;
    if (!list) return NULL;
    list->list.null = false;
    return pair(b, TN_AND, null_term(b, x.col, false), list);
}

/* (SELECT count(*) …) = 0, > 0, >= 1 and the like: all that is asked is
 * whether there are any. */
static const TreeNode *count_term(Build *b, const Expr *w) {
    if (w->kind != EX_BINARY || w->rown || w->a->konst == w->b->konst || (w->op != OP_EQ && w->op != OP_NE && !(w->op >= OP_LT && w->op <= OP_GE))) return NULL;
    const bool turned = w->a->konst;
    const Expr *of = turned ? w->b : w->a;
    Value c;
    if (of->kind != EX_SUBQUERY || of->rown || of->subcol || of->sub->ncols != 1 || !eval_quiet(b->ctx, turned ? w->a : w->b, &c) || (c.type != VT_INT && c.type != VT_REAL)) return NULL;
    bool holds[3]; /* for none, one, and any number more */
    for (int i = 0; i < 3; i++) {
        const Value n = i < 2 ? v_int(i) : v_real(INFINITY);
        holds[i] = turned ? op_holds(w->op, value_compare(c, n)) : op_holds(w->op, value_compare(n, c));
    }
    const double at = c.type == VT_INT ? (double)c.u.i : c.u.r;
    if (holds[0] == holds[1] || holds[1] != holds[2] || ((w->op == OP_EQ || w->op == OP_NE) && at >= 1)) return NULL;
    const TreeNode *n = exists_term(b, of, true);
    return n && holds[0] ? not_of(b, n) : n;
}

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
    if (w->kind == EX_EXISTS) return exists_term(b, w, false);
    if (w->kind == EX_IN) {
        const TreeNode *set = in_column(b, w);
        if (set) return w->negated ? not_of(b, set) : set;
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
    if (!n) n = count_term(b, w);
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
    if (l->set) return false;
    const int64_t head[6] = {x->cols[n->slot], l->nint, l->nreal, l->ntext, l->null, l->none};
    for (int i = 0; i < l->ntext; i++) {
        if (!l->texts[i].whole) return false;
        const uint64_t two[2] = {l->texts[i].a, l->texts[i].b};
        if (!key_add(k, two, sizeof two)) return false;
    }
    return key_add(k, head, sizeof head) && key_add(k, l->ints, sizeof *l->ints * (size_t)l->nint) && key_add(k, l->reals, sizeof *l->reals * (size_t)l->nreal);
}

bool coltree_key(const ColTree *x, TermKey *k) { return node_key(x, x->root, k); }
