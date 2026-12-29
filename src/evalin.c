/* x IN (…): lists, subqueries, sets of their values (inset.c); and row
 * values, (a, b) < (c, d) and (a, b) IN (…). See eval_int.h. */
#include "eval_int.h"
#include "inset.h"
#include "util.h"

static const Expr no_affinity_expr; /* (EX_LITERAL: no affinity, no collation) */

/* Where the set of a subquery's values vals is kept, and in which arena. */
static struct InCache *in_cache(EvalCtx *ctx, const Expr *e, const Value *vals, Arena **a) {
    struct Once *o = e->sub->once;
    const bool all = o && o->done && o->vals == vals; /* (for the statement's other rows, too) */
    Arena *was = eval_keeping(ctx);
    *a = all ? o->a : ctx->arena;
    ctx->arena = was;
    return all ? &o->in : e->in;
}

/* Are the values vals those that c saw last? Else it sees them now. */
static bool same_list(struct InCache *c, const Expr *e, const Value *vals, size_t n) {
    const unsigned run = vals == e->sub->out ? e->sub->out_run : 0;
    if (c->src == vals && c->n == n && c->run == run) return true;
    c->src = vals;
    c->n = n;
    c->run = run;
    c->built = false;
    return false;
}

/* x [NOT] IN (SELECT …): compared with the subquery column's affinity. */
static bool eval_in_select(EvalCtx *ctx, const Expr *e, Value a, Value *out) {
    const Value *vals;
    size_t n;
    if (!ctx->subquery) return db_error(ctx->err, "syntax_error", e->off, "subqueries are not allowed here");
    if (in_by_index(ctx, e, a, out)) return true;
    if (ctx->err && ctx->err->set) return false;
    if (!ctx->subquery(ctx, e, 0, &vals, &n)) return false;
    if (n == 0) {
        *out = v_int(e->negated ? 1 : 0);
        return true;
    }
    if (a.type == VT_NULL) {
        *out = v_null();
        return true;
    }
    /* the first result column as run (through SELECT * and compounds) */
    const Expr *col = e->sub->res0 ? e->sub->res0 : &no_affinity_expr; /* (VALUES: none) */
    const int coll = in_select_coll(e);
    Arena *keep;
    struct InCache *c = in_cache(ctx, e, vals, &keep);
    if (c && n >= 8 && same_list(c, e, vals, n)) {
        if (!c->built) {
            Arena *was = ctx->arena;
            ctx->arena = keep;
            in_set_build(ctx, c, e->a, col, vals, n, coll);
            ctx->arena = was;
        }
        *out = negate_if(in_set_probe(ctx, c, e->a, col, a, coll), e->negated);
        return true;
    }
    bool saw_null = false;
    const bool whole = a.type == VT_INT && expr_affinity_of(e->a) != AFF_TEXT && expr_affinity_of(col) != AFF_TEXT; /* (as most ids are) */
    for (size_t i = 0; i < n; i++) {
        if (whole && vals[i].type == VT_INT && vals[i].u.i != a.u.i) continue;
        Value r = compare_exprs(ctx, OP_EQ, e->a, a, col, vals[i], coll);
        if (r.type == VT_NULL) saw_null = true;
        else if (r.u.i) {
            *out = v_int(e->negated ? 0 : 1);
            return true;
        }
    }
    *out = saw_null ? v_null() : v_int(e->negated ? 1 : 0);
    return true;
}

static bool const_list(const Expr *e) {
    for (int i = 0; i < e->nargs; i++) {
        if (!e->args[i]->konst) return false;
    }
    return true;
}

/* ---- row values ---- */

/* One side of a row value comparison: an EX_ROW (values evaluated as
 * needed) or a row subquery (run once: its first row, or NULLs). */
typedef struct RowSide {
    const Expr *e;
    const Value *vals; /* subquery: its first row; NULL: it had none */
    const Expr *affrow; /* an EX_ROW whose values give the affinities and collations instead, or NULL */
} RowSide;

static bool row_side(EvalCtx *ctx, const Expr *e, const Expr *affrow, RowSide *s) {
    s->e = e;
    s->vals = NULL;
    s->affrow = affrow && affrow->kind == EX_ROW ? affrow : NULL;
    if (e->kind == EX_ROW) return true;
    const Value *vals;
    size_t n;
    if (!ctx->subquery) return db_error(ctx->err, "syntax_error", e->off, "subqueries are not allowed here");
    if (!ctx->subquery(ctx, e, 1, &vals, &n)) return false;
    s->vals = n ? vals : NULL;
    return true;
}

/* Value i of a side, and the expression that gives its affinity and collation. */
static bool row_value(EvalCtx *ctx, const RowSide *s, int i, const Expr **x, Value *v) {
    if (s->e->kind == EX_ROW) {
        *x = s->affrow ? s->affrow->args[i] : s->e->args[i];
        return eval_expr(ctx, s->e->args[i], v);
    }
    const Select *q = s->e->sub;
    *x = q->res && i < q->nres ? q->res[i] : &no_affinity_expr;
    *v = s->vals ? s->vals[i] : v_null();
    return true;
}

/* The collation of a pair: columns that a row subquery gives have none (nor
 * an explicit one), as in SQLite 3.55 (3.45: only for = in WHERE). */
static int pair_collation(const RowSide *l, const Expr *lx, const RowSide *r, const Expr *rx) {
    return compare_collation(l->e->kind == EX_ROW ? lx : &no_affinity_expr, !r || r->e->kind == EX_ROW ? rx : &no_affinity_expr);
}

/* x IN (VALUES …) or a compound: the values of earlier rows or cores need
 * not have the affinities of the last one's expressions, which SQLite gives
 * them (and x) in its ephemeral table; converted once as they are made. */
void in_values_affinity(EvalCtx *ctx, const Expr *e, Value *vals, size_t n) {
    const Select *q = e->sub;
    const int k = e->rown ? e->rown : 1;
    if (!q->res || q->nres < k) return;
    for (int i = 0; i < k; i++) {
        const Expr *lx = e->a;
        if (e->rown && lx->kind == EX_ROW) lx = lx->args[i];
        else if (e->rown) lx = lx->sub->res && i < lx->sub->nres ? lx->sub->res[i] : &no_affinity_expr;
        int aff = in_affinity(expr_affinity_of(lx), expr_affinity_of(q->res[i]));
        if (aff == NO_AFFINITY || aff == AFF_NONE) continue;
        for (size_t r = 0; r < n; r++) {
            Value *v = &vals[r * (size_t)k + (size_t)i];
            *v = apply_affinity(ctx->arena, *v, (Affinity)aff);
        }
    }
}

/* SQLite's row value comparison (codeVectorCompare): pairs compared left
 * to right with their own affinities and collations; =, <>, IS and IS NOT
 * combine every pair (a false pair decides), <, <=, >, >= are decided by
 * the first pair that is not equal (NULL if it has a NULL). */
bool row_compare(EvalCtx *ctx, OpKind op, const Expr *l, const Expr *r, int n, const Expr *raff, Value *out) {
    RowSide ls, rs;
    if (!row_side(ctx, l, NULL, &ls) || !row_side(ctx, r, raff, &rs)) return false;
    const bool order = op >= OP_LT && op <= OP_GE;
    const OpKind strict = op == OP_LE ? OP_LT : op == OP_GE ? OP_GT : op;
    const OpKind pair = op == OP_NE ? OP_EQ : op == OP_ISNOT ? OP_IS : op;
    bool saw_null = false;
    for (int i = 0; i < n; i++) {
        const Expr *lx, *rx;
        Value a, b;
        if (!row_value(ctx, &ls, i, &lx, &a) || !row_value(ctx, &rs, i, &rx, &b)) return false;
        const int coll = pair_collation(&ls, lx, &rs, rx);
        if (rs.affrow) { /* VALUES rows: both sides take the IN's affinity (SQLite's ephemeral table) */
            int aff = in_affinity(expr_affinity_of(lx), expr_affinity_of(rx));
            if (aff != NO_AFFINITY) {
                a = apply_affinity(ctx->arena, a, (Affinity)aff);
                b = apply_affinity(ctx->arena, b, (Affinity)aff);
            }
            lx = rx = &no_affinity_expr;
        }
        if (order) {
            Value c = compare_exprs(ctx, i == n - 1 ? op : strict, lx, a, rx, b, coll);
            if (i == n - 1 || c.type == VT_NULL || c.u.i) {
                *out = c;
                return true;
            }
            Value eq = compare_exprs(ctx, OP_EQ, lx, a, rx, b, coll);
            if (!(eq.type == VT_INT && eq.u.i)) break;
            continue;
        }
        Value c = compare_exprs(ctx, pair, lx, a, rx, b, coll);
        if (c.type == VT_NULL) {
            saw_null = true;
        } else if (!c.u.i) {
            *out = v_int(op == OP_NE || op == OP_ISNOT);
            return true;
        }
    }
    if (order) *out = v_int(0);
    else *out = saw_null ? v_null() : v_int(op == OP_EQ || op == OP_IS);
    return true;
}

/* The rows of (a, b) IN (SELECT x, y …): a hash set of them from the
 * second time on that the same ones are tested, as for single values. */
typedef struct RowSet {
    const Expr **lx, **rx; /* per column: what gives either side's affinity, */
    int *coll;             /* … and the collation */
    const Value *vals;     /* n rows of k values */
    size_t n;
    int k;
} RowSet;

/* 1 row r is equal to l, 0 it may be (a NULL), -1 it is not. */
static int row_equal(EvalCtx *ctx, const RowSet *s, const Value *l, size_t r) {
    const Value *v = s->vals + r * (size_t)s->k;
    int is = 1;
    for (int i = 0; i < s->k; i++) {
        const Value c = compare_exprs(ctx, OP_EQ, s->lx[i], l[i], s->rx[i], v[i], s->coll[i]);
        if (c.type == VT_NULL) is = 0;
        else if (!c.u.i) return -1;
    }
    return is;
}

/* False: it has a NULL. */
static bool row_hash(EvalCtx *ctx, const RowSet *s, const Value *v, uint64_t *h) {
    *h = 0;
    for (int i = 0; i < s->k; i++) {
        uint64_t x;
        if (!equal_hash(ctx, s->lx[i], s->rx[i], v[i], s->coll[i], &x)) return false;
        *h = mix64(*h + x);
    }
    return true;
}

static void row_set_build(EvalCtx *ctx, struct InCache *c, const RowSet *s) {
    size_t cap = 16;
    while (cap < s->n * 2) cap *= 2;
    c->mask = cap - 1;
    c->slots = in_set_room(ctx, c, 0, sizeof *c->slots * cap);
    for (size_t i = 0; i < cap; i++) c->slots[i] = -1;
    c->odd = in_set_room(ctx, c, 1, sizeof *c->odd * (s->n + 1));
    c->nodd = 0;
    for (size_t r = 0; r < s->n; r++) {
        const Value *v = s->vals + r * (size_t)s->k;
        uint64_t h;
        if (!row_hash(ctx, s, v, &h)) {
            c->odd[c->nodd++] = r;
            continue;
        }
        size_t at = h & c->mask;
        bool have = false;
        for (; c->slots[at] >= 0 && !have; at = (at + 1) & c->mask) {
            const Value *w = s->vals + (size_t)c->slots[at] * (size_t)s->k;
            have = true; /* (the very same row: many of them would make the probes long) */
            for (int i = 0; have && i < s->k; i++) have = value_compare(v[i], w[i]) == 0;
        }
        if (!have) c->slots[at] = (int64_t)r;
    }
    c->built = true;
}

/* As row_equal, of all rows. */
static int row_set_find(EvalCtx *ctx, struct InCache *c, const RowSet *s, const Value *l) {
    uint64_t h;
    if (!row_hash(ctx, s, l, &h)) { /* (l has a NULL: some row may be equal) */
        for (size_t r = 0; r < s->n; r++) {
            if (row_equal(ctx, s, l, r) == 0) return 0;
        }
        return -1;
    }
    for (size_t at = h & c->mask; c->slots[at] >= 0; at = (at + 1) & c->mask) {
        if (row_equal(ctx, s, l, (size_t)c->slots[at]) == 1) return 1;
    }
    for (size_t i = 0; i < c->nodd; i++) {
        if (row_equal(ctx, s, l, c->odd[i]) == 0) return 0;
    }
    return -1;
}

/* (a, b) IN (SELECT x, y …) and (a, b) IN ((1, 2), …): true if a row is
 * equal, else NULL if a row could be (a NULL pair), else false. A list of
 * two or more rows is a VALUES subquery to SQLite: its last row gives every
 * row's affinities and collations (as a compound's last core). */
static bool eval_in_row(EvalCtx *ctx, const Expr *e, Value *out) {
    const int k = e->rown;
    bool saw_null = false;
    if (!e->sub) {
        for (int j = 0; j < e->nargs; j++) {
            Value c = v_null();
            if (!row_compare(ctx, OP_EQ, e->a, e->args[j], k, e->nargs > 1 ? e->args[e->nargs - 1] : NULL, &c)) return false;
            saw_null = saw_null || c.type == VT_NULL;
            if (c.type == VT_INT && c.u.i) {
                *out = v_int(!e->negated);
                return true;
            }
        }
        *out = saw_null ? v_null() : v_int(e->negated);
        return true;
    }
    const Value *vals;
    size_t n;
    if (!ctx->subquery) return db_error(ctx->err, "syntax_error", e->off, "subqueries are not allowed here");
    if (!ctx->subquery(ctx, e, 0, &vals, &n)) return false;
    if (n == 0) {
        *out = v_int(e->negated);
        return true;
    }
    RowSide ls;
    if (!row_side(ctx, e->a, NULL, &ls)) return false;
    Value *lv = arena_alloc_raw(ctx->arena, sizeof(Value) * (size_t)k);
    const Expr **lx = arena_alloc_raw(ctx->arena, sizeof(Expr *) * (size_t)k);
    for (int i = 0; i < k; i++) {
        if (!row_value(ctx, &ls, i, &lx[i], &lv[i])) return false;
    }
    const Select *q = e->sub;
    RowSet s = {lx, arena_alloc_raw(ctx->arena, sizeof(Expr *) * (size_t)k), arena_alloc_raw(ctx->arena, sizeof(int) * (size_t)k), vals, n, k};
    for (int i = 0; i < k; i++) {
        s.rx[i] = q->res && i < q->nres ? q->res[i] : &no_affinity_expr; /* (VALUES: none) */
        s.coll[i] = pair_collation(&ls, lx[i], NULL, s.rx[i]);
    }
    int is = -1;
    Arena *keep;
    struct InCache *c = in_cache(ctx, e, vals, &keep);
    const bool again = c && same_list(c, e, vals, n);
    if (again && n >= 8) {
        if (!c->built) {
            Arena *was = ctx->arena;
            ctx->arena = keep;
            row_set_build(ctx, c, &s);
            ctx->arena = was;
        }
        is = row_set_find(ctx, c, &s, lv);
    } else {
        for (size_t r = 0; r < n && is < 1; r++) {
            const int x = row_equal(ctx, &s, lv, r);
            if (x > is) is = x;
        }
    }
    *out = is == 0 ? v_null() : v_int((is == 1) != e->negated);
    return true;
}

bool eval_in(EvalCtx *ctx, const Expr *e, Value *out) {
    if (e->rown) return eval_in_row(ctx, e, out);
    Value a;
    if (!eval_expr(ctx, e->a, &a)) return false;
    if (e->sub) return eval_in_select(ctx, e, a, out);
    if (e->nargs == 0) {
        *out = v_int(e->negated ? 1 : 0);
        return true;
    }
    if (a.type == VT_NULL) {
        *out = v_null();
        return true;
    }
    /* SQLite: a IN (x, y) is a = +x OR a = +y — list values have no
     * affinity, even columns and CASTs; only the left side's counts */
    static const Expr no_affinity; /* EX_LITERAL */
    struct InCache *c = e->in;
    if (c && e->nargs >= 8 && !e->coll && (c->built || const_list(e))) {
        if (!c->built) { /* a long constant list: one set for the statement */
            Arena *was = eval_keeping(ctx);
            Value *vals = arena_alloc_raw(ctx->arena, sizeof(Value) * (size_t)e->nargs);
            bool ok = true;
            for (int i = 0; i < e->nargs && ok; i++) ok = eval_expr(ctx, e->args[i], &vals[i]);
            if (ok) in_set_build(ctx, c, e->a, &no_affinity, vals, (size_t)e->nargs, COLL_BINARY);
            ctx->arena = was;
            if (!ok) return false;
        }
        *out = negate_if(in_set_probe(ctx, c, e->a, &no_affinity, a, COLL_BINARY), e->negated);
        return true;
    }
    bool saw_null = false;
    for (int i = 0; i < e->nargs; i++) {
        Value b;
        if (!eval_expr(ctx, e->args[i], &b)) return false;
        Value r = compare_exprs(ctx, OP_EQ, e->a, a, &no_affinity, b, e->coll);
        if (r.type == VT_NULL) saw_null = true;
        else if (r.u.i) {
            *out = v_int(e->negated ? 0 : 1);
            return true;
        }
    }
    *out = saw_null ? v_null() : v_int(e->negated ? 1 : 0);
    return true;
}
