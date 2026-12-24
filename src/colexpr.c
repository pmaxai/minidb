/* Expressions over the column copies: see colexpr.h. */
#include "colexpr.h"

#include "colcache_int.h"
#include "coltree.h"
#include "functions.h"

#include <math.h>
#include <string.h>

typedef enum { EN_COL, EN_CONST, EN_NEG, EN_ADD, EN_SUB, EN_MUL, EN_DIV, EN_MOD, EN_IF, EN_COND, EN_ELSE } NodeKind;

enum { COLS_MOST = 8 };

typedef struct ExprNode {
    NodeKind kind;
    int slot;             /* EN_COL: its place in ColExpr.cols */
    const ColTree *cond;  /* EN_IF, EN_COND */
    const Expr *w;        /* … as written, for rows it cannot decide */
    ColCache *cs[TREE_COLS];
    const struct ExprNode *a, *b;
    uint8_t *k;           /* a block's values (all but EN_COL) */
    int64_t *v;
} ExprNode;

typedef struct Build {
    EvalCtx *ctx;
    Table *t;
    ColExpr *x;
    int nodes;
} Build;

/* ---- the expression as nodes ---- */

static ExprNode *node(Build *b, NodeKind kind, const ExprNode *l, const ExprNode *r) {
    enum { NODES_MOST = 24 };
    if (++b->nodes > NODES_MOST) return NULL;
    ExprNode *n = arena_alloc(b->ctx->arena, sizeof *n);
    n->kind = kind;
    n->a = l;
    n->b = r;
    if (kind != EN_COL) {
        n->k = arena_alloc_raw(b->ctx->arena, CC_B);
        n->v = arena_alloc_raw(b->ctx->arena, CC_B * sizeof *n->v);
    }
    return n;
}

static const ExprNode *constant(Build *b, Value v) {
    if (v.type != VT_NULL && v.type != VT_INT && v.type != VT_REAL) return NULL;
    ExprNode *n = node(b, EN_CONST, NULL, NULL);
    if (!n) return NULL;
    int64_t x = 0;
    if (v.type == VT_INT) x = v.u.i;
    if (v.type == VT_REAL) memcpy(&x, &v.u.r, sizeof x);
    memset(n->k, v.type == VT_NULL ? 0 : v.type == VT_INT ? 1 : 2, CC_B);
    for (int i = 0; i < CC_B; i++) n->v[i] = x;
    return n;
}

static int column(Build *b, int col) {
    ColExpr *x = b->x;
    for (int i = 0; i < x->ncols; i++) {
        if (x->cols[i] == col) return i;
    }
    if (x->ncols == COLS_MOST) return -1;
    x->cols[x->ncols] = col;
    return x->ncols++;
}

static const ExprNode *of(Build *b, const Expr *e);

static ExprNode *cond_node(Build *b, NodeKind kind, const Expr *w, const ExprNode *l, const ExprNode *r) {
    const ColTree *c = coltree_of(b->ctx, w, b->t);
    if (!c) return NULL;
    for (int i = 0; i < c->ncols; i++) {
        if (column(b, c->cols[i]) < 0) return NULL;
    }
    ExprNode *n = node(b, kind, l, r);
    if (!n) return NULL;
    n->cond = c;
    n->w = w;
    return n;
}

/* CASE from its i-th WHEN on. */
static const ExprNode *case_from(Build *b, const Expr *e, int i) {
    if (i + 1 >= e->nargs) return e->b ? of(b, e->b) : constant(b, v_null());
    const Expr *w = e->args[i];
    if (e->a) { /* CASE x WHEN y */
        Expr *eq = arena_alloc(b->ctx->arena, sizeof *eq);
        *eq = (Expr){.kind = EX_BINARY, .op = OP_EQ, .a = e->a, .b = e->args[i], .off = e->off, .bound = true, .coll = compare_collation(e->a, e->args[i])};
        w = eq;
    }
    const ExprNode *then = of(b, e->args[i + 1]), *rest = then ? case_from(b, e, i + 2) : NULL;
    return rest ? cond_node(b, EN_IF, w, then, rest) : NULL;
}

static const ExprNode *of(Build *b, const Expr *e) {
    if (e->sub || e->win || e->rown) return NULL;
    if (e->konst) {
        Value v;
        DbError *saved = b->ctx->err, scratch = {0};
        b->ctx->err = &scratch;
        const bool ok = eval_expr(b->ctx, e, &v);
        b->ctx->err = saved;
        return ok ? constant(b, v) : NULL;
    }
    switch (e->kind) {
    case EX_COLUMN: {
        if (e->depth || e->col < 0 || e->col >= b->t->ncols) return NULL;
        const int at = column(b, e->col);
        ExprNode *n = at < 0 ? NULL : node(b, EN_COL, NULL, NULL);
        if (n) n->slot = at;
        return n;
    }
    case EX_UNARY: {
        if (e->op != OP_NEG && e->op != OP_POS) break;
        const ExprNode *a = of(b, e->a);
        return !a || e->op == OP_POS ? a : node(b, EN_NEG, a, NULL);
    }
    case EX_BINARY: {
        const NodeKind k = e->op == OP_ADD ? EN_ADD : e->op == OP_SUB ? EN_SUB : e->op == OP_MUL ? EN_MUL : e->op == OP_DIV ? EN_DIV : e->op == OP_MOD ? EN_MOD : EN_COND;
        if (k == EN_COND) break;
        const ExprNode *l = of(b, e->a), *r = l ? of(b, e->b) : NULL;
        return r ? node(b, k, l, r) : NULL;
    }
    case EX_CASE: return e->nargs >= 2 ? case_from(b, e, 0) : NULL;
    case EX_FUNC: {
        if (!e->fdef || e->nargs < 2) return NULL;
        if (strcmp(e->fdef->name, "iif") == 0 || strcmp(e->fdef->name, "if") == 0) {
            if (e->nargs > 3) return NULL;
            const ExprNode *l = of(b, e->args[1]), *r = !l ? NULL : e->nargs == 3 ? of(b, e->args[2]) : constant(b, v_null());
            return r ? cond_node(b, EN_IF, e->args[0], l, r) : NULL;
        }
        if (e->nargs != 2 || (strcmp(e->fdef->name, "coalesce") != 0 && strcmp(e->fdef->name, "ifnull") != 0)) return NULL;
        const ExprNode *l = of(b, e->args[0]), *r = l ? of(b, e->args[1]) : NULL;
        return r ? node(b, EN_ELSE, l, r) : NULL;
    }
    default: break;
    }
    return cond_node(b, EN_COND, e, NULL, NULL);
}

/* Which column's texts can be the node's value: -1 none, -2 several. */
static int texts_of(const ColExpr *x, const ExprNode *n) {
    if (n->kind == EN_COL) return x->cols[n->slot];
    if (n->kind != EN_IF && n->kind != EN_ELSE) return -1;
    const int a = texts_of(x, n->a), b = texts_of(x, n->b);
    return a == -1 || a == b ? b : b == -1 ? a : -2;
}

const ColExpr *colexpr_of(EvalCtx *ctx, const Expr *e, Table *t) {
    if (!colcache_on() || t->rows.len >= CC_UNDECIDED || expr_collation(e)) return NULL;
    ColExpr *x = arena_alloc(ctx->arena, sizeof *x);
    Build b = {ctx, t, x, 0};
    x->root = of(&b, e);
    if (!x->root || x->root->kind == EN_CONST || !x->ncols) return NULL;
    x->e = e;
    x->text = texts_of(x, x->root);
    return x;
}

/* ---- a block of rows ---- */

typedef struct Run {
    EvalCtx *ctx;
    Table *t;
    const ColView *cols;
    size_t lo, n;
    uint8_t odd[CC_B]; /* rows whose value the loops cannot tell */
    bool any_odd;
} Run;

static inline double real_at(uint8_t k, int64_t v) {
    double d;
    if (k == 1) return (double)v;
    memcpy(&d, &v, sizeof d);
    return d;
}

static inline void put_real(double d, uint8_t *k, int64_t *v) {
    *k = isnan(d) ? 0 : 2;
    memcpy(v, &d, sizeof d);
}

/* One row of an operation on numbers (kinds 1 and 2), as eval.c's. */
static void one(NodeKind op, uint8_t ka, int64_t a, uint8_t kb, int64_t b, uint8_t *k, int64_t *v) {
    *v = 0;
    if (ka == 1 && kb == 1) {
        *k = 1;
        switch (op) {
        case EN_ADD: if (!__builtin_add_overflow(a, b, v)) return; break;
        case EN_SUB: if (!__builtin_sub_overflow(a, b, v)) return; break;
        case EN_MUL: if (!__builtin_mul_overflow(a, b, v)) return; break;
        default:
            if (b == 0) {
                *k = 0;
                return;
            }
            if (op == EN_MOD) {
                *v = b == -1 ? 0 : a % b;
                return;
            }
            if (b != -1 || a != INT64_MIN) {
                *v = a / b;
                return;
            }
        }
    }
    const double x = real_at(ka, a), y = real_at(kb, b);
    if (op == EN_DIV && y == 0) {
        *k = 0;
        return;
    }
    put_real(op == EN_ADD ? x + y : op == EN_SUB ? x - y : op == EN_MUL ? x * y : x / y, k, v);
}

/* Every row's kind is `kind`. */
static bool all_are(const uint8_t *k, size_t n, uint8_t kind) {
    uint8_t other = 0;
    for (size_t i = 0; i < n; i++) other |= k[i] ^ kind;
    return !other;
}

static void operation(Run *r, NodeKind op, const uint8_t *ka, const int64_t *a, const uint8_t *kb, const int64_t *b, uint8_t *restrict k, int64_t *restrict v) {
    const size_t n = r->n;
    if ((op == EN_ADD || op == EN_SUB || op == EN_MUL) && all_are(ka, n, 1) && all_are(kb, n, 1)) {
        uint64_t far = 0; /* (numbers that might overflow) */
        const uint64_t edge = op == EN_MUL ? 1ull << 31 : 1ull << 62;
        for (size_t i = 0; i < n; i++) far |= (uint64_t)((uint64_t)a[i] + edge >= 2 * edge) | (uint64_t)((uint64_t)b[i] + edge >= 2 * edge);
        if (!far) {
            memset(k, 1, n);
            if (op == EN_ADD) for (size_t i = 0; i < n; i++) v[i] = a[i] + b[i];
            else if (op == EN_SUB) for (size_t i = 0; i < n; i++) v[i] = a[i] - b[i];
            else for (size_t i = 0; i < n; i++) v[i] = a[i] * b[i];
            return;
        }
    }
    for (size_t i = 0; i < n; i++) {
        if (!ka[i] || !kb[i]) {
            k[i] = 0;
            v[i] = 0;
        }
        if (ka[i] > 2 || kb[i] > 2 || (op == EN_MOD && (ka[i] == 2 || kb[i] == 2))) { /* (a text beside a NULL gives NULL, too) */
            r->odd[i] = 1;
            r->any_odd = true;
            k[i] = 0;
        } else if (ka[i] && kb[i]) {
            one(op, ka[i], a[i], kb[i], b[i], &k[i], &v[i]);
        }
    }
}

static bool block(Run *r, const ExprNode *n, const uint8_t **k, const int64_t **v);

/* The condition's masks; what it does not decide is evaluated. */
static bool decide(Run *r, const ExprNode *n, uint8_t *yes, uint8_t *no) {
    uint8_t open[CC_B];
    if (coltree_masks(n->cond, n->cs, r->lo, r->n, yes, no, open)) return true;
    EvalCtx *ctx = r->ctx;
    const EvalCtx was = *ctx;
    DbError scratch = {0};
    ctx->err = &scratch;
    bool ok = true;
    for (size_t i = 0; i < r->n && ok; i++) {
        if (!open[i]) continue;
        const Row *row = r->t->rows.items[r->lo + i];
        ctx->row = row->vals;
        ctx->rowid = row->rowid;
        Value x;
        ok = eval_expr(ctx, n->w, &x);
        const int t = ok ? value_truth(x) : -1;
        yes[i] = t == 1;
        no[i] = t == 0;
    }
    *ctx = was;
    return ok;
}

static bool block(Run *r, const ExprNode *n, const uint8_t **k, const int64_t **v) {
    if (n->kind == EN_COL) {
        *k = r->cols[n->slot].kind + r->lo;
        *v = r->cols[n->slot].iv + r->lo;
        return true;
    }
    *k = n->k;
    *v = n->v;
    if (n->kind == EN_CONST) return true;
    const uint8_t *ka = NULL, *kb = NULL;
    const int64_t *a = NULL, *b = NULL;
    if (n->a && !block(r, n->a, &ka, &a)) return false;
    if (n->b && !block(r, n->b, &kb, &b)) return false;
    uint8_t *restrict to = n->k, yes[CC_B], no[CC_B];
    int64_t *restrict out = n->v;
    switch (n->kind) {
    case EN_NEG:
        for (size_t i = 0; i < r->n; i++) {
            to[i] = ka[i];
            if (ka[i] == 1 && a[i] != INT64_MIN) out[i] = -a[i];
            else if (ka[i]) put_real(-real_at(ka[i], a[i]), &to[i], &out[i]);
            if (ka[i] > 2) r->odd[i] = 1, r->any_odd = true;
        }
        return true;
    case EN_COND:
        if (!decide(r, n, yes, no)) return false;
        for (size_t i = 0; i < r->n; i++) to[i] = yes[i] | no[i];
        for (size_t i = 0; i < r->n; i++) out[i] = yes[i];
        return true;
    case EN_IF:
        if (!decide(r, n, yes, no)) return false;
        for (size_t i = 0; i < r->n; i++) to[i] = yes[i] ? ka[i] : kb[i];
        for (size_t i = 0; i < r->n; i++) out[i] = yes[i] ? a[i] : b[i];
        return true;
    case EN_ELSE:
        for (size_t i = 0; i < r->n; i++) to[i] = ka[i] ? ka[i] : kb[i];
        for (size_t i = 0; i < r->n; i++) out[i] = ka[i] ? a[i] : b[i];
        return true;
    default:
        operation(r, n->kind, ka, a, kb, b, to, out);
        return true;
    }
}

/* The rows the loops left, one by one. */
static bool odd_rows(Run *r, const ColExpr *x, uint8_t *k, int64_t *v) {
    EvalCtx *ctx = r->ctx;
    const EvalCtx was = *ctx;
    DbError scratch = {0};
    ctx->err = &scratch;
    bool ok = true;
    for (size_t i = 0; i < r->n && ok; i++) {
        if (!r->odd[i]) continue;
        const Row *row = r->t->rows.items[r->lo + i];
        ctx->row = row->vals;
        ctx->rowid = row->rowid;
        Value y;
        ok = eval_expr(ctx, x->e, &y) && (y.type == VT_NULL || y.type == VT_INT || y.type == VT_REAL);
        if (!ok) break;
        k[i] = y.type == VT_NULL ? 0 : y.type == VT_INT ? 1 : 2;
        if (y.type == VT_INT) v[i] = y.u.i;
        else if (y.type == VT_REAL) memcpy(&v[i], &y.u.r, sizeof v[i]);
    }
    *ctx = was;
    return ok;
}

/* The conditions' columns, brought up to date by colcache_views. */
static bool caches(Table *t, const ExprNode *n) {
    if (!n) return true;
    for (int i = 0; n->cond && i < n->cond->ncols; i++) {
        ((ExprNode *)n)->cs[i] = cc_get(t, n->cond->cols[i]);
        if (!n->cs[i]) return false;
    }
    return caches(t, n->a) && caches(t, n->b);
}

bool colexpr_view(EvalCtx *ctx, const ColExpr *x, Table *t, ColView *out) {
    ColView cols[COLS_MOST];
    if (!colcache_views(t, x->cols, x->ncols, cols) || !caches(t, x->root)) return false;
    const size_t n = t->rows.len;
    uint8_t *k = arena_alloc_raw(ctx->arena, n + 1);
    int64_t *v = arena_alloc_raw(ctx->arena, sizeof *v * (n + 1));
    Run *r = arena_alloc(ctx->arena, sizeof *r);
    *r = (Run){.ctx = ctx, .t = t, .cols = cols};
    for (size_t lo = 0; lo < n; lo += CC_B) {
        r->lo = lo;
        r->n = n - lo < CC_B ? n - lo : CC_B;
        if (r->any_odd) memset(r->odd, 0, sizeof r->odd);
        r->any_odd = false;
        const uint8_t *bk;
        const int64_t *bv;
        if (!block(r, x->root, &bk, &bv)) return false;
        memcpy(k + lo, bk, r->n);
        memcpy(v + lo, bv, sizeof *v * r->n);
        if (r->any_odd && !odd_rows(r, x, k + lo, v + lo)) return false;
        if (x->text != -1) continue;
        for (size_t i = lo; i < lo + r->n; i++) {
            if (k[i] > 2) return false;
        }
    }
    *out = (ColView){k, v, n};
    return true;
}
