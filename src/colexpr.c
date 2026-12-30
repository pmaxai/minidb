/* Expressions over the column copies, as nodes: see colexpr.h. */
#include "colexpr_int.h"

#include "coltree.h"
#include "ftshits.h"
#include "functions.h"
#include "vecscan.h"

#include <string.h>

typedef struct Build {
    EvalCtx *ctx;
    Table *t;
    ColExpr *x;
    size_t rows;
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
        n->v = arena_alloc(b->ctx->arena, CC_B * sizeof *n->v); /* (0 beside a NULL: topkeys.c looks at both at once) */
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

static bool plain_text(const Expr *e) { return e->kind == EX_COLUMN && e->aff == AFF_TEXT; }

/* a op b, both computed. */
static const ExprNode *compared_with(Build *b, OpKind op, const Expr *e, const Expr *other, int coll) {
    const ExprNode *l = of(b, e), *r = l ? of(b, other) : NULL;
    ExprNode *n = r ? node(b, EN_CMP, l, r) : NULL;
    if (!n) return NULL;
    n->op = op;
    n->texts = !coll && plain_text(e) && plain_text(other);
    return n;
}

/* A condition that is no tree over single columns: of its parts. */
static const ExprNode *of_parts(Build *b, const Expr *e) {
    if (e->kind == EX_ROWCMP) {
        const Expr *parts = row_comparison(b->ctx->arena, e);
        return parts ? of(b, parts) : NULL;
    }
    if (e->kind == EX_BETWEEN && !e->coll_lo && !e->coll_hi) {
        const ExprNode *l = compared_with(b, OP_GE, e->a, e->b, 0), *r = l ? compared_with(b, OP_LE, e->a, e->c, 0) : NULL, *n = r ? node(b, EN_AND, l, r) : NULL;
        return n && e->negated ? node(b, EN_NOT, n, NULL) : n;
    }
    if (e->kind == EX_UNARY && e->op == OP_NOT) {
        const ExprNode *a = of(b, e->a);
        return a ? node(b, EN_NOT, a, NULL) : NULL;
    }
    if (e->kind != EX_BINARY) return NULL;
    if (e->op == OP_AND || e->op == OP_OR) {
        const ExprNode *l = of(b, e->a), *r = l ? of(b, e->b) : NULL;
        return r ? node(b, e->op == OP_AND ? EN_AND : EN_OR, l, r) : NULL;
    }
    if (e->op != OP_EQ && e->op != OP_NE && !(e->op >= OP_LT && e->op <= OP_GE)) return NULL;
    return compared_with(b, e->op, e->a, e->b, e->coll);
}

/* computed: over the copies of the values of its expressions. */
static ExprNode *cond_node(Build *b, NodeKind kind, const Expr *w, bool computed, const ExprNode *l, const ExprNode *r) {
    const Expr *x = computed ? computed_term(b->ctx, w, b->t, b->rows) : w;
    const ColTree *c = x ? coltree_of(b->ctx, x, b->t) : NULL;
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

/* Is e's value that of a condition: 1, 0 or NULL? */
static bool is_condition(const Expr *e) {
    if (e->kind == EX_BINARY) return e->op == OP_AND || e->op == OP_OR || (e->op >= OP_EQ && e->op <= OP_GE);
    return e->kind == EX_BETWEEN || e->kind == EX_IN || e->kind == EX_ROWCMP || (e->kind == EX_UNARY && e->op == OP_NOT);
}

/* CASE WHEN w THEN l ELSE r END. */
static const ExprNode *choose(Build *b, const Expr *w, const ExprNode *l, const ExprNode *r) {
    ExprNode *n = cond_node(b, EN_IF, w, false, l, r);
    if (n) return n;
    const ExprNode *when = of_parts(b, w);
    if (!when) return cond_node(b, EN_IF, w, true, l, r);
    n = node(b, EN_CHOOSE, when, l);
    if (n) n->c = r;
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
    return rest ? choose(b, w, then, rest) : NULL;
}

static const ExprNode *column_node(Build *b, int col) {
    const int at = column(b, col);
    ExprNode *n = at < 0 ? NULL : node(b, EN_COL, NULL, NULL);
    if (n) n->slot = at;
    return n;
}

/* A distance to a vector that is the same for all rows: worked out for whole
 * blocks, so not where few rows are asked for. */
static const ExprNode *distance_node(Build *b, const Expr *e) {
    const Source src = {.t = b->t};
    const Db *db = b->ctx->db;
    const Expr *qe;
    int metric, col;
    Value q;
    DbError scratch = {0};
    ColExpr *x = b->x;
    if (b->rows * 64 < b->t->rows.len || !vec_distance_term(e, &src, &metric, &col, &qe) || (db && (db->plan || db->dry)) || x->ndist == 4) return NULL;
    if (!eval_silent(b->ctx, qe, &q) || (q.type == VT_TEXT && !vector_of_text(b->ctx, (Expr *)qe, q, &q, &scratch)) || q.type != VT_VECTOR) return NULL;
    ExprNode *n = node(b, EN_DIST, NULL, NULL);
    if (!n) return NULL;
    n->slot = col;
    n->metric = metric;
    n->q = q;
    return x->dist[x->ndist++] = n;
}

/* A function of numbers, called for each row. */
static const ExprNode *of_call(Build *b, const Expr *e) {
    const char *name = e->fdef->name;
    if (!e->fdef->fn || e->fdef->nondet || e->nargs < 1 || e->nargs > 3 || strcmp(name, "iif") == 0 || strcmp(name, "if") == 0 || strcmp(name, "coalesce") == 0) return NULL;
    const ColExpr was = *b->x;
    const int nodes = b->nodes;
    const ExprNode *arg[3] = {NULL};
    bool ok = true;
    for (int i = 0; i < e->nargs && ok; i++) ok = (arg[i] = of(b, e->args[i])) != NULL;
    ExprNode *n = ok && b->x->ndist > was.ndist ? node(b, EN_CALL, arg[0], arg[1]) : NULL;
    if (!n) {
        *b->x = was;
        b->nodes = nodes;
        return NULL;
    }
    n->c = arg[2];
    n->w = e;
    return n;
}

static const ExprNode *of_nodes(Build *b, const Expr *e);
static const ExprNode *of(Build *b, const Expr *e) {
    const ColExpr was = *b->x;
    const ExprNode *n = of_nodes(b, e);
    if (n || e->kind == EX_COLUMN) return n;
    *b->x = was;
    const Expr *c = computed_numbers(b->ctx, e, b->t, b->rows); /* (its values may have a copy of their own) */
    return c ? column_node(b, c->col) : NULL;
}

static const ExprNode *of_nodes(Build *b, const Expr *e) {
    if (e->sub || e->win || (e->rown && e->kind != EX_ROWCMP)) return NULL;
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
        return e->depth || e->col < 0 || e->col >= b->t->ncols ? NULL : column_node(b, e->col);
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
    case EX_LOOKUP: {
        if (!e->dim->hits || e->dim->hits->base != b->t || b->x->ndist == 4) break;
        ExprNode *n = node(b, EN_DIST, NULL, NULL); /* (as distances that are there for all rows) */
        if (!n) return NULL;
        n->k = e->dim->hits->kind;
        n->v = e->dim->hits->real;
        n->whole = true;
        return b->x->dist[b->x->ndist++] = n;
    }
    case EX_CASE: return e->nargs >= 2 ? case_from(b, e, 0) : NULL;
    case EX_FUNC: {
        const ExprNode *d = distance_node(b, e);
        if (d) return d;
        if (e->fdef && e->nargs == 1 && strcmp(e->fdef->name, "abs") == 0) {
            const ExprNode *a = of(b, e->args[0]);
            return a ? node(b, EN_ABS, a, NULL) : NULL;
        }
        if (!e->fdef) return NULL;
        const int far = b->x->ndist;
        const ExprNode *call = of_call(b, e);
        if (call && b->x->ndist > far) return call; /* (else its values may have a copy) */
        if (e->nargs < 2) return NULL;
        if (strcmp(e->fdef->name, "iif") == 0 || strcmp(e->fdef->name, "if") == 0) {
            if (e->nargs > 3) return NULL;
            const ExprNode *l = of(b, e->args[1]), *r = !l ? NULL : e->nargs == 3 ? of(b, e->args[2]) : constant(b, v_null());
            return r ? choose(b, e->args[0], l, r) : NULL;
        }
        if (e->nargs != 2 || (strcmp(e->fdef->name, "coalesce") != 0 && strcmp(e->fdef->name, "ifnull") != 0)) return NULL;
        const ExprNode *l = of(b, e->args[0]), *r = l ? of(b, e->args[1]) : NULL;
        return r ? node(b, EN_ELSE, l, r) : NULL;
    }
    default: break;
    }
    const ExprNode *n = cond_node(b, EN_COND, e, false, NULL, NULL);
    if (!n) n = of_parts(b, e);
    return n || !is_condition(e) ? n : cond_node(b, EN_COND, e, true, NULL, NULL);
}

/* Which column's texts can be the node's value: -1 none, -2 several. */
static int texts_of(const ColExpr *x, const ExprNode *n) {
    if (n->kind == EN_COL) return x->cols[n->slot] < COMPUTED ? x->cols[n->slot] : -1;
    if (n->kind != EN_IF && n->kind != EN_ELSE && n->kind != EN_CHOOSE) return -1;
    const int a = texts_of(x, n->kind == EN_CHOOSE ? n->c : n->a), b = texts_of(x, n->b);
    return a == -1 || a == b ? b : b == -1 ? a : -2;
}

const ColExpr *colexpr_of(EvalCtx *ctx, const Expr *e, Table *t, size_t rows) {
    if (!colcache_on() || t->rows.len >= CC_UNDECIDED || expr_collation(e)) return NULL;
    ColExpr *x = arena_alloc(ctx->arena, sizeof *x);
    Build b = {ctx, t, x, rows, 0};
    x->root = of(&b, e);
    if (!x->root || x->root->kind == EN_CONST || !(x->ncols || x->ndist)) return NULL;
    x->e = e;
    x->text = texts_of(x, x->root);
    return x;
}

int colexpr_column(const ColExpr *x) { return x->root->kind == EN_COL ? x->cols[x->root->slot] : -1; }

/* ---- one with a distance in it ---- */

/* Is the distance in n, and is n's value for each row a + b * distance, with
 * numbers that are the row's (1), or that rounded, or a + b * that (2)? 0: not
 * in it, -1: n is something else. *strict: without the distance there is no
 * value either. */
static int linear(const ExprNode *n, bool *strict) {
    if (!n || n->kind == EN_COL || n->kind == EN_CONST || n->kind == EN_COND) return 0;
    if (n->kind == EN_DIST) return n->q.type == VT_VECTOR; /* (else a number the row has: a rank) */
    const int a = linear(n->a, strict), b = linear(n->b, strict), c = linear(n->c, strict);
    if (a < 0 || b < 0 || c < 0) return -1;
    if (!a && !b && !c) return 0;
    const int most = a > b ? (a > c ? a : c) : b > c ? b : c;
    switch (n->kind) {
    case EN_NEG: return a;
    case EN_ADD:
    case EN_SUB: return a && b && most > 1 ? -1 : most;
    case EN_MUL: return a && b ? -1 : most;
    case EN_DIV: return b ? -1 : a;
    case EN_CHOOSE:
        *strict = false;
        return a ? -1 : most;
    case EN_IF:
    case EN_ELSE: *strict = false; return most;
    case EN_CALL: return strcmp(n->w->fdef->name, "round") == 0 && !b ? 2 : -1;
    default: return -1;
    }
}

bool colexpr_linear(const ColExpr *x, int *col, bool *l2, Value *q, bool *strict) {
    *strict = true;
    if (x->text != -1 || linear(x->root, strict) < 1) return false;
    const ExprNode *d = NULL;
    for (int i = 0; i < x->ndist; i++) {
        const ExprNode *n = x->dist[i];
        if (n->q.type != VT_VECTOR) continue;
        if (d && (n->slot != d->slot || n->metric != d->metric || n->q.n != d->q.n || memcmp(n->q.u.v, d->q.u.v, sizeof(float) * d->q.n) != 0)) return false;
        d = n;
    }
    *col = d->slot;
    *l2 = d->metric == 1;
    *q = d->q;
    return true;
}
