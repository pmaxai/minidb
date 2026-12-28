/* Expressions over the column copies: see colexpr.h. */
#include "colexpr.h"

#include "colcache_int.h"
#include "coltree.h"
#include "distance.h"
#include "ftshits.h"
#include "functions.h"
#include "threads.h"
#include "vecscan.h"

#include <math.h>
#include <string.h>

typedef enum { EN_COL, EN_CONST, EN_NEG, EN_ABS, EN_ADD, EN_SUB, EN_MUL, EN_DIV, EN_MOD, EN_IF, EN_COND, EN_ELSE, EN_CHOOSE, EN_CMP, EN_AND, EN_OR, EN_NOT, EN_DIST, EN_CALL } NodeKind;

enum { COLS_MOST = 8 };

typedef struct ExprNode {
    NodeKind kind;
    int slot;             /* EN_COL: its place in ColExpr.cols */
    const ColTree *cond;  /* EN_IF, EN_COND */
    const Expr *w;        /* … as written, for rows it cannot decide; EN_CALL: the call, its arguments a, b, c */
    ColCache *cs[TREE_COLS];
    const struct ExprNode *a, *b, *c; /* (EN_CHOOSE: c, if a then b) */
    OpKind op;            /* EN_CMP */
    bool texts;           /* … texts compare byte by byte, too */
    int metric;           /* EN_DIST: 1: l2; of column slot */
    Value q;              /* … to this vector */
    bool whole;           /* … k and v are those of all rows */
    uint8_t *k;           /* a block's values (all but EN_COL) */
    int64_t *v;
} ExprNode;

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

typedef double __attribute__((may_alias)) Real; /* a double in an array of ColView.iv */

/* The values as doubles (of kind 0: anything). */
static const Real *doubles_of(const uint8_t *k, const int64_t *v, size_t n, bool ints, Real *restrict room) {
    if (!ints) return (const Real *)v; /* (kinds 0 and 2) */
    const Real *d = (const Real *)v;
    for (size_t i = 0; i < n; i++) room[i] = k[i] == 1 ? (double)v[i] : d[i];
    return room;
}

/* a op b where in each row one at least is a real or NULL, as loops that the
 * compiler makes SIMD of, over few enough rows for the first cache. False:
 * not so. */
static bool operation_real(NodeKind op, const uint8_t *ka, const int64_t *a, const uint8_t *kb, const int64_t *b, uint8_t *restrict k, int64_t *restrict v, size_t n) {
    enum { PART = 512 };
    uint8_t top = 0, ia = 0, ib = 0;
    for (size_t i = 0; i < n; i++) {
        const uint8_t more = ka[i] > kb[i] ? ka[i] : kb[i];
        top = more > top ? more : top;
        ia |= ka[i];
        ib |= kb[i];
    }
    if (op == EN_MOD || top > 2 || (ia & ib & 1)) return false; /* (kind 1 has the lowest bit) */
    for (size_t lo = 0; lo < n; lo += PART) {
        const size_t m = n - lo < PART ? n - lo : PART;
        Real ra[PART], rb[PART], *restrict to = (Real *)(v + lo);
        const Real *x = doubles_of(ka + lo, a + lo, m, ia & 1, ra), *y = doubles_of(kb + lo, b + lo, m, ib & 1, rb);
        if (op == EN_ADD) for (size_t i = 0; i < m; i++) to[i] = x[i] + y[i];
        else if (op == EN_SUB) for (size_t i = 0; i < m; i++) to[i] = x[i] - y[i];
        else if (op == EN_MUL) for (size_t i = 0; i < m; i++) to[i] = x[i] * y[i];
        else for (size_t i = 0; i < m; i++) to[i] = y[i] == 0 ? NAN : x[i] / y[i];
        uint8_t all = 2;
        for (size_t i = 0; i < m; i++) {
            const uint8_t both = (uint8_t)((ka[lo + i] != 0) & (kb[lo + i] != 0)) * 2;
            k[lo + i] = both;
            all &= both;
        }
        for (size_t i = 0; i < m && !all; i++) v[lo + i] &= -(int64_t)(k[lo + i] != 0); /* (without a branch: some are NULL in no order) */
        double sum = 0;
        for (size_t i = 0; i < m; i++) sum = to[i] != to[i] ? 1 : sum;
        for (size_t i = 0; i < m && sum != 0; i++) {
            if (isnan(to[i])) k[lo + i] = 0, v[lo + i] = 0;
        }
    }
    return true;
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
    if (operation_real(op, ka, a, kb, b, k, v, n)) return;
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

static inline bool holds(OpKind op, int c) {
    switch (op) {
    case OP_EQ: return c == 0;
    case OP_NE: return c != 0;
    case OP_LT: return c < 0;
    case OP_LE: return c <= 0;
    case OP_GT: return c > 0;
    default: return c >= 0;
    }
}

static inline Value number_at(uint8_t k, int64_t v) { return k == 1 ? v_int(v) : v_real(real_at(k, v)); }

static void comparison(Run *r, const ExprNode *n, const uint8_t *ka, const int64_t *a, const uint8_t *kb, const int64_t *b, uint8_t *restrict k, int64_t *restrict v) {
    const size_t m = r->n;
    if (all_are(ka, m, 1) && all_are(kb, m, 1)) {
        memset(k, 1, m);
        switch (n->op) {
        case OP_EQ: for (size_t i = 0; i < m; i++) v[i] = a[i] == b[i]; return;
        case OP_NE: for (size_t i = 0; i < m; i++) v[i] = a[i] != b[i]; return;
        case OP_LT: for (size_t i = 0; i < m; i++) v[i] = a[i] < b[i]; return;
        case OP_LE: for (size_t i = 0; i < m; i++) v[i] = a[i] <= b[i]; return;
        case OP_GT: for (size_t i = 0; i < m; i++) v[i] = a[i] > b[i]; return;
        default: for (size_t i = 0; i < m; i++) v[i] = a[i] >= b[i]; return;
        }
    }
    for (size_t i = 0; i < m; i++) {
        v[i] = 0;
        k[i] = ka[i] && kb[i];
        if (!k[i]) continue;
        if (ka[i] <= 2 && kb[i] <= 2) {
            v[i] = holds(n->op, value_compare(number_at(ka[i], a[i]), number_at(kb[i], b[i])));
        } else if (n->texts && ka[i] == 4 && kb[i] == 4 && a[i] != b[i]) { /* (their first 8 bytes) */
            v[i] = holds(n->op, (uint64_t)a[i] < (uint64_t)b[i] ? -1 : 1);
        } else {
            r->odd[i] = 1;
            r->any_odd = true;
        }
    }
}

/* Is a number true? 1, 0, -1 NULL; a text: its row is odd. */
static inline int truth(Run *r, size_t i, uint8_t k, int64_t v) {
    if (k > 2) r->odd[i] = 1, r->any_odd = true;
    return k == 1 ? v != 0 : k == 2 ? real_at(k, v) != 0 : -1;
}

/* Rows lo … hi - 1's distances; odd: those that have none to tell (another
 * kind or number of dimensions; NULL: such rows get the kind 3). */
typedef struct Distances {
    const Table *t;
    const ExprNode *n;
    size_t lo, hi, base;
    const uint32_t *ix; /* (NULL: all) rows ix[lo] … */
    uint8_t *k;
    int64_t *v;
} Distances;

static void *distances_run(void *arg) {
    enum { AHEAD_ROW = 24, AHEAD_VEC = 6 };
    const Distances *j = arg;
    const ExprNode *n = j->n;
    Row *const *rows = j->t->rows.items;
    const uint32_t *ix = j->ix;
    for (size_t x = j->lo; x < j->hi; x++) {
        const size_t p = ix ? ix[x] : x;
        if (x + AHEAD_ROW < j->hi) __builtin_prefetch(rows[ix ? ix[x + AHEAD_ROW] : x + AHEAD_ROW]);
        if (x + AHEAD_VEC < j->hi) {
            const Value *next = &rows[ix ? ix[x + AHEAD_VEC] : x + AHEAD_VEC]->vals[n->slot];
            for (size_t off = 0; next->type == VT_VECTOR && off < (size_t)next->n * sizeof(float); off += 64) __builtin_prefetch((const char *)next->u.v + off);
        }
        const Value *v = &rows[p]->vals[n->slot];
        const size_t i = p - j->base;
        double d = 0;
        j->v[i] = 0;
        j->k[i] = v->type == VT_NULL ? 0 : v->type == VT_VECTOR && v->n == n->q.n ? 2 : 3;
        if (j->k[i] != 2) continue;
        if (n->metric == 1) d = distance_l2(v->u.v, n->q.u.v, n->q.n);
        else if (!distance_cosine(v->u.v, n->q.u.v, n->q.n, &d)) d = NAN;
        put_real(d, &j->k[i], &j->v[i]);
    }
    return NULL;
}

/* All rows' distances at once, on all cores (of the m that ix lists, if it does). */
static void distances_of_all(EvalCtx *ctx, const Table *t, ExprNode *n, const uint32_t *ix, size_t m) {
    enum { MIN_PER_THREAD = 8192, MOST = 64 };
    if (!ix) m = t->rows.len;
    size_t nt = (size_t)threads_max() < m / MIN_PER_THREAD ? (size_t)threads_max() : m / MIN_PER_THREAD;
    nt = nt < 1 ? 1 : nt > MOST ? MOST : nt;
    Distances job[MOST];
    n->k = arena_alloc_raw(ctx->arena, t->rows.len + 1);
    n->v = arena_alloc_raw(ctx->arena, sizeof *n->v * (t->rows.len + 1));
    if (ix) memset(n->k, 0, t->rows.len);
    if (ix) memset(n->v, 0, sizeof *n->v * t->rows.len); /* (numbers that are none, as what was there might be, slow the loops down) */
    n->whole = true;
    (void)distance_method(); /* (before the threads read it) */
    for (size_t i = 0; i < nt; i++) job[i] = (Distances){t, n, m * i / nt, m * (i + 1) / nt, 0, ix, n->k, n->v};
    threads_run(job, sizeof *job, (int)nt, distances_run);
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
    if (n->kind == EN_DIST) {
        if (n->whole) *k += r->lo, *v += r->lo;
        else distances_run(&(Distances){r->t, n, r->lo, r->lo + r->n, r->lo, NULL, n->k, n->v});
        for (size_t i = 0; i < r->n; i++) {
            if ((*k)[i] == 3) r->odd[i] = 1, r->any_odd = true;
        }
        return true;
    }
    const uint8_t *ka = NULL, *kb = NULL, *kc = NULL;
    const int64_t *a = NULL, *b = NULL, *c = NULL;
    if (n->a && !block(r, n->a, &ka, &a)) return false;
    if (n->b && !block(r, n->b, &kb, &b)) return false;
    if (n->c && !block(r, n->c, &kc, &c)) return false;
    uint8_t *restrict to = n->k, yes[CC_B], no[CC_B];
    int64_t *restrict out = n->v;
    switch (n->kind) {
    case EN_NEG:
        if (all_are(ka, r->n, 2)) {
            memset(to, 2, r->n);
            for (size_t i = 0; i < r->n; i++) out[i] = a[i] ^ INT64_MIN;
            return true;
        }
        for (size_t i = 0; i < r->n; i++) {
            to[i] = ka[i];
            if (ka[i] == 1 && a[i] != INT64_MIN) out[i] = -a[i];
            else if (ka[i]) put_real(-real_at(ka[i], a[i]), &to[i], &out[i]);
            if (ka[i] > 2) r->odd[i] = 1, r->any_odd = true;
        }
        return true;
    case EN_ABS:
        for (size_t i = 0; i < r->n; i++) {
            to[i] = ka[i];
            out[i] = a[i];
            if (ka[i] == 1) out[i] = a[i] < 0 && a[i] != INT64_MIN ? -a[i] : a[i];
            else if (ka[i] == 2) put_real(fabs(real_at(2, a[i])), &to[i], &out[i]);
            if (ka[i] > 2 || (ka[i] == 1 && a[i] == INT64_MIN)) r->odd[i] = 1, r->any_odd = true;
        }
        return true;
    case EN_CMP:
        comparison(r, n, ka, a, kb, b, to, out);
        return true;
    case EN_CALL: {
        DbError *was = r->ctx->err, scratch = {0};
        r->ctx->err = &scratch;
        for (size_t i = 0; i < r->n; i++) {
            const uint8_t kinds[3] = {ka[i], kb ? kb[i] : 0, kc ? kc[i] : 0};
            const int64_t of[3] = {a[i], b ? b[i] : 0, c ? c[i] : 0};
            Value arg[3], y;
            bool ok = kinds[0] <= 2 && kinds[1] <= 2 && kinds[2] <= 2;
            for (int j = 0; j < 3; j++) arg[j] = kinds[j] ? number_at(kinds[j], of[j]) : v_null();
            ok = ok && n->w->fdef->fn(r->ctx, n->w, n->w->nargs, arg, &y) && (y.type == VT_NULL || y.type == VT_INT || y.type == VT_REAL);
            to[i] = 0;
            out[i] = 0;
            if (!ok) r->odd[i] = 1, r->any_odd = true;
            else if (y.type == VT_INT) to[i] = 1, out[i] = y.u.i;
            else if (y.type == VT_REAL) put_real(y.u.r, &to[i], &out[i]);
        }
        r->ctx->err = was;
        return true;
    }
    case EN_AND:
    case EN_OR:
        for (size_t i = 0; i < r->n; i++) {
            const int x = truth(r, i, ka[i], a[i]), y = truth(r, i, kb[i], b[i]), ends = n->kind == EN_OR; /* (a value that settles it) */
            to[i] = x == ends || y == ends || (x >= 0 && y >= 0);
            out[i] = to[i] && (x == ends || y == ends ? ends : !ends);
        }
        return true;
    case EN_NOT:
        for (size_t i = 0; i < r->n; i++) {
            const int x = truth(r, i, ka[i], a[i]);
            to[i] = x >= 0;
            out[i] = x == 0;
        }
        return true;
    case EN_CHOOSE:
        for (size_t i = 0; i < r->n; i++) {
            const bool x = truth(r, i, ka[i], a[i]) == 1;
            to[i] = x ? kb[i] : kc[i];
            out[i] = x ? b[i] : c[i];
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
    return caches(t, n->a) && caches(t, n->b) && caches(t, n->c);
}

bool colexpr_view(EvalCtx *ctx, const ColExpr *x, Table *t, const uint32_t *ix, size_t m, ColView *out) {
    ColView cols[COLS_MOST];
    if (!colcache_views(t, x->cols, x->ncols, cols) || !caches(t, x->root)) return false;
    const size_t n = t->rows.len;
    for (int i = 0; i < x->ndist; i++) {
        if (x->dist[i]->q.type == VT_VECTOR) distances_of_all(ctx, t, x->dist[i], ix, m);
    }
    uint8_t *k = arena_alloc_raw(ctx->arena, n + 1);
    int64_t *v = arena_alloc_raw(ctx->arena, sizeof *v * (n + 1));
    Run *r = arena_alloc(ctx->arena, sizeof *r);
    *r = (Run){.ctx = ctx, .t = t, .cols = cols};
    bool *some = ix ? arena_alloc(ctx->arena, cc_nblocks(n) + 1) : NULL; /* the blocks with rows of ix */
    for (size_t i = 0; i < m && ix; i++) some[ix[i] / CC_B] = true;
    for (size_t lo = 0; lo < n; lo += CC_B) {
        if (some && !some[lo / CC_B]) {
            memset(k + lo, 0, n - lo < CC_B ? n - lo : CC_B);
            continue;
        }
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

/* ---- as a condition ---- */

struct ColCond {
    const ColExpr *x;
    uint64_t version; /* the table's, when the columns were read */
    ColView cols[COLS_MOST];
    Run r;
};

ColCond *colexpr_cond(EvalCtx *ctx, const ColExpr *x, Table *t) {
    ColCond *c = arena_alloc(ctx->arena, sizeof *c);
    if (!colcache_views(t, x->cols, x->ncols, c->cols) || !caches(t, x->root)) return NULL;
    c->x = x;
    c->version = t->version;
    c->r = (Run){.ctx = ctx, .t = t, .cols = c->cols};
    return c;
}

size_t colexpr_pass(ColCond *c, uint32_t *pos, size_t m) {
    Run *r = &c->r;
    if (!m) return 0;
    if (r->t->version != c->version) return SIZE_MAX;
    r->lo = (pos[0] & ~CC_UNDECIDED) / CC_B * CC_B;
    r->n = r->t->rows.len - r->lo < CC_B ? r->t->rows.len - r->lo : CC_B;
    if (r->any_odd) memset(r->odd, 0, sizeof r->odd);
    r->any_odd = false;
    const uint8_t *k;
    const int64_t *v;
    if (!block(r, c->x->root, &k, &v)) return SIZE_MAX;
    size_t o = 0;
    for (size_t j = 0; j < m; j++) {
        const size_t i = (pos[j] & ~CC_UNDECIDED) - r->lo;
        if (r->odd[i] || k[i] > 2) pos[o++] = pos[j] | CC_UNDECIDED;
        else if (k[i] == 1 ? v[i] != 0 : k[i] == 2 && real_at(2, v[i]) != 0) pos[o++] = pos[j];
    }
    return o;
}
