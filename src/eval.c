#include "eval.h"
#include "func_json.h"
#include "fts_match.h"
#include "catalog.h"
#include "functions.h"
#include "textutil.h"
#include "util.h"

#include <math.h>
#include <string.h>

/* A real result that is NaN becomes NULL, as in SQLite. */
static Value real_result(double r) { return isnan(r) ? v_null() : v_real(r); }

static Value arith(OpKind op, Value a, Value b) {
    a = value_to_numeric(a);
    b = value_to_numeric(b);
    if (a.type == VT_INT && b.type == VT_INT) {
        int64_t x = a.u.i, y = b.u.i, r;
        switch (op) {
        case OP_ADD:
            if (!__builtin_add_overflow(x, y, &r)) return v_int(r);
            return real_result((double)x + (double)y);
        case OP_SUB:
            if (!__builtin_sub_overflow(x, y, &r)) return v_int(r);
            return real_result((double)x - (double)y);
        case OP_MUL:
            if (!__builtin_mul_overflow(x, y, &r)) return v_int(r);
            return real_result((double)x * (double)y);
        case OP_DIV:
            if (y == 0) return v_null();
            if (x == INT64_MIN && y == -1) return v_real(-(double)INT64_MIN);
            return v_int(x / y);
        default: break;
        }
        return v_null();
    }
    double x = value_as_real(a), y = value_as_real(b);
    switch (op) {
    case OP_ADD: return real_result(x + y);
    case OP_SUB: return real_result(x - y);
    case OP_MUL: return real_result(x * y);
    case OP_DIV: return y == 0.0 ? v_null() : real_result(x / y);
    default: break;
    }
    return v_null();
}

static Value modulo(Value a, Value b) {
    Value na = value_to_numeric(a), nb = value_to_numeric(b);
    bool real = na.type == VT_REAL || nb.type == VT_REAL;
    /* SQLite's real path takes the operands' integer values again from the
     * original values: text by its leading integer ('3.5e1' % 3 = 0.0). */
    int64_t x = real ? value_as_int_arg(a) : value_as_int(na);
    int64_t y = real ? value_as_int_arg(b) : value_as_int(nb);
    if (y == 0) return v_null();
    int64_t r = (y == -1) ? 0 : x % y;
    return real ? v_real((double)r) : v_int(r);
}

static Value bitop(OpKind op, Value a, Value b) {
    int64_t x = value_as_int_arg(a), y = value_as_int_arg(b);
    uint64_t ux = (uint64_t)x;
    switch (op) {
    case OP_BITAND: return v_int(x & y);
    case OP_BITOR: return v_int(x | y);
    case OP_SHL:
    case OP_SHR: {
        bool left = op == OP_SHL;
        if (y < 0) {
            left = !left;
            y = y == INT64_MIN ? 64 : -y;
        }
        if (y >= 64) return v_int(left || x >= 0 ? 0 : -1);
        if (left) return v_int((int64_t)(ux << y));
        /* arithmetic shift right without relying on implementation-defined >> */
        if (x >= 0) return v_int((int64_t)(ux >> y));
        return v_int((int64_t)~(~ux >> y));
    }
    default: break;
    }
    return v_null();
}

bool text_too_big(EvalCtx *ctx, uint32_t off) {
    db_error(ctx->err, "too_complex", off, "string or blob too big");
    db_error_hint(ctx->err, "texts and blobs are limited to %u bytes", MAX_TEXT_BYTES);
    return false;
}

static Value concat(EvalCtx *ctx, Value a, Value b) {
    Value ta = value_to_text(ctx->arena, a);
    Value tb = value_to_text(ctx->arena, b);
    size_t n = (size_t)ta.n + tb.n;
    char *s = arena_alloc_raw(ctx->arena, n + 1);
    if (ta.n) memcpy(s, ta.u.s, ta.n);
    if (tb.n) memcpy(s + ta.n, tb.u.s, tb.n);
    s[n] = 0;
    return v_text(s, (uint32_t)n);
}

Value op_binary(EvalCtx *ctx, OpKind op, Value a, Value b) {
    if (op == OP_IS || op == OP_ISNOT) {
        bool eq;
        if (a.type == VT_NULL || b.type == VT_NULL) eq = a.type == b.type;
        else eq = value_compare(a, b) == 0;
        return v_int(op == OP_IS ? eq : !eq);
    }
    if (op == OP_AND || op == OP_OR) {
        int x = value_truth(a), y = value_truth(b);
        if (op == OP_AND) {
            if (x == 0 || y == 0) return v_int(0);
            if (x < 0 || y < 0) return v_null();
            return v_int(1);
        }
        if (x == 1 || y == 1) return v_int(1);
        if (x < 0 || y < 0) return v_null();
        return v_int(0);
    }
    if (a.type == VT_NULL || b.type == VT_NULL) return v_null();
    switch (op) {
    case OP_EQ: return v_int(value_compare(a, b) == 0);
    case OP_NE: return v_int(value_compare(a, b) != 0);
    case OP_LT: return v_int(value_compare(a, b) < 0);
    case OP_LE: return v_int(value_compare(a, b) <= 0);
    case OP_GT: return v_int(value_compare(a, b) > 0);
    case OP_GE: return v_int(value_compare(a, b) >= 0);
    case OP_ADD:
    case OP_SUB:
    case OP_MUL:
    case OP_DIV: return arith(op, a, b);
    case OP_MOD: return modulo(a, b);
    case OP_BITAND:
    case OP_BITOR:
    case OP_SHL:
    case OP_SHR: return bitop(op, a, b);
    case OP_CONCAT: return concat(ctx, a, b);
    default: break;
    }
    return v_null();
}

Value op_unary(OpKind op, Value a) {
    if (a.type == VT_NULL) return a;
    switch (op) {
    case OP_POS: return a;
    case OP_NOT: return v_int(!value_truth(a));
    case OP_NEG: {
        Value n = value_to_numeric(a);
        if (n.type == VT_INT) {
            if (n.u.i == INT64_MIN) return v_real(-(double)INT64_MIN);
            return v_int(-n.u.i);
        }
        return v_real(-n.u.r);
    }
    case OP_BITNOT: return v_int(~value_as_int_arg(a));
    default: break;
    }
    return v_null();
}

#define NO_AFFINITY (-1)

/* Affinity of an expression: a column's affinity (a column without a type
 * has BLOB affinity, AFF_NONE), CAST's target, COLLATE's operand's, else
 * NO_AFFINITY. */
static int expr_affinity(const Expr *e) {
    if (e->kind == EX_COLUMN) return e->aff;
    if (e->kind == EX_CAST) return e->cast_aff;
    if (e->kind == EX_COLLATE) return expr_affinity(e->a); /* (SQLite: COLLATE keeps its operand's) */
    /* (SELECT …): its first result column's, known once it ran */
    if (e->kind == EX_SUBQUERY && e->sub && e->sub->res0) return expr_affinity(e->sub->res0);
    return NO_AFFINITY;
}

int expr_affinity_of(const Expr *e) { return expr_affinity(e); }

static bool is_numeric_aff(int a) {
    return a == AFF_NUMERIC || a == AFF_INTEGER || a == AFF_REAL;
}

/* SQLite's affinity of a comparison (sqlite3CompareAffinity): numeric if
 * both sides have one and either is numeric, none if both have another,
 * else the one side's. */
static int in_affinity(int fa, int fb) {
    if (fa != NO_AFFINITY && fb != NO_AFFINITY) return is_numeric_aff(fa) || is_numeric_aff(fb) ? AFF_NUMERIC : AFF_NONE;
    return fa != NO_AFFINITY ? fa : fb;
}

/* What it does to the values (as OP_Eq): numbers alone stay as they are;
 * if one is a text, a numeric affinity makes texts numbers and a text
 * affinity makes numbers texts, on both sides. */
static void compare_affinity_of(EvalCtx *ctx, int fa, int fb, Value *a, Value *b) {
    if (a->type != VT_TEXT && b->type != VT_TEXT) return;
    const int aff = in_affinity(fa, fb);
    if (is_numeric_aff(aff)) {
        if (a->type == VT_TEXT) *a = apply_affinity(ctx->arena, *a, AFF_NUMERIC);
        if (b->type == VT_TEXT) *b = apply_affinity(ctx->arena, *b, AFF_NUMERIC);
    } else if (aff == AFF_TEXT) {
        *a = apply_affinity(ctx->arena, *a, AFF_TEXT);
        *b = apply_affinity(ctx->arena, *b, AFF_TEXT);
    }
}

static void compare_affinity(EvalCtx *ctx, const Expr *e, Value *a, Value *b) {
    compare_affinity_of(ctx, expr_affinity(e->a), expr_affinity(e->b), a, b);
}

/* A value of an IN set, or tested against one: SQLite keeps the set's with
 * the comparison's affinity. */
static Value in_value(EvalCtx *ctx, const Expr *left, const Expr *col, Value v) {
    const int aff = in_affinity(expr_affinity(left), expr_affinity(col));
    if (is_numeric_aff(aff)) return v.type == VT_TEXT ? apply_affinity(ctx->arena, v, AFF_NUMERIC) : v;
    return aff == AFF_TEXT ? apply_affinity(ctx->arena, v, AFF_TEXT) : v;
}

/* Compares a and b (with comparison affinity from their expressions). */
/* A comparison under a collation (texts compared with it). */
static Value compare_coll(EvalCtx *ctx, OpKind op, Value a, Value b, int coll) {
    bool cmp = (op >= OP_EQ && op <= OP_GE) || op == OP_IS || op == OP_ISNOT;
    if (!coll || !cmp || a.type != VT_TEXT || b.type != VT_TEXT) return op_binary(ctx, op, a, b);
    int c = value_compare_coll(a, b, coll);
    switch (op) {
    case OP_EQ:
    case OP_IS: return v_int(c == 0);
    case OP_NE:
    case OP_ISNOT: return v_int(c != 0);
    case OP_LT: return v_int(c < 0);
    case OP_LE: return v_int(c <= 0);
    case OP_GT: return v_int(c > 0);
    default: return v_int(c >= 0);
    }
}

static Value compare_exprs(EvalCtx *ctx, OpKind op, const Expr *ea, Value a, const Expr *eb, Value b, int coll) {
    compare_affinity_of(ctx, expr_affinity(ea), expr_affinity(eb), &a, &b);
    return compare_coll(ctx, op, a, b, coll);
}

static const Expr no_affinity_expr; /* (EX_LITERAL: no affinity, no collation) */

static Value negate_if(Value v, bool neg) {
    if (!neg || v.type == VT_NULL) return v;
    return v_int(!value_truth(v));
}

/* ---- IN sets ----
 * Testing x IN (SELECT …) against every value is O(n) per row; when the
 * same values are tested a second time (an uncorrelated subquery), they go
 * into a hash set. Which side of the comparison converts depends only on
 * the affinities, so the values are converted once (as compare_affinity
 * would), and x per probe; equal values under = hash alike (integral reals
 * as integers, as distinct_key). */
static uint64_t mix64(uint64_t h) {
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdULL;
    h ^= h >> 33;
    h *= 0xc4ceb9fe1a85ec53ULL;
    return h ^ (h >> 33);
}

static uint64_t value_hash(Value v) {
    if (v.type == VT_REAL && v.u.r >= -9223372036854775808.0 && v.u.r < 9223372036854775808.0 &&
        (double)(int64_t)v.u.r == v.u.r) {
        v = v_int((int64_t)v.u.r);
    }
    switch (v.type) {
    case VT_INT: return mix64((uint64_t)v.u.i ^ 0x1234567ULL);
    case VT_REAL: {
        uint64_t b;
        memcpy(&b, &v.u.r, sizeof b);
        return mix64(b ^ 0x7654321ULL);
    }
    case VT_TEXT:
    case VT_BLOB: {
        uint64_t h = 1469598103934665603ULL ^ (uint64_t)v.type;
        for (uint32_t i = 0; i < v.n; i++) h = (h ^ (uint8_t)v.u.s[i]) * 1099511628211ULL;
        return mix64(h);
    }
    default: return 0;
    }
}

bool equal_hash(EvalCtx *ctx, const Expr *left, const Expr *right, Value v, int coll, uint64_t *h) {
    if (v.type == VT_NULL) return false;
    v = in_value(ctx, left, right, v);
    *h = value_hash(value_coll_key(ctx->arena, v, coll));
    return true;
}

static void in_set_build(EvalCtx *ctx, struct InCache *c, const Expr *left, const Expr *col, const Value *vals,
                         size_t n, int coll) {
    size_t cap = 16;
    while (cap < n * 2) cap *= 2;
    c->mask = cap - 1;
    c->slots = arena_alloc_raw(ctx->arena, sizeof *c->slots * cap);
    for (size_t i = 0; i < cap; i++) c->slots[i] = -1;
    c->keys = arena_alloc_raw(ctx->arena, sizeof *c->keys * (n + 1));
    c->has_null = false;
    for (size_t i = 0; i < n; i++) {
        Value k = in_value(ctx, left, col, vals[i]);
        k = value_coll_key(ctx->arena, k, coll); /* (texts equal under the collation are the same key) */
        c->keys[i] = k;
        if (k.type == VT_NULL) {
            c->has_null = true;
            continue;
        }
        size_t s = value_hash(k) & c->mask;
        while (c->slots[s] >= 0 && value_compare(c->keys[c->slots[s]], k) != 0) s = (s + 1) & c->mask;
        c->slots[s] = (int64_t)i; /* (each value once: a column of few values would make long chains) */
    }
    c->built = true;
}

/* 1 found, 0 not (NULL if the set holds a NULL); a is not NULL. */
static Value in_set_probe(EvalCtx *ctx, const struct InCache *c, const Expr *left, const Expr *col, Value a,
                          int coll) {
    a = in_value(ctx, left, col, a);
    a = value_coll_key(ctx->arena, a, coll);
    for (size_t s = value_hash(a) & c->mask; c->slots[s] >= 0; s = (s + 1) & c->mask) {
        Value r = op_binary(ctx, OP_EQ, a, c->keys[c->slots[s]]);
        if (r.type == VT_INT && r.u.i) return v_int(1);
    }
    return c->has_null ? v_null() : v_int(0);
}

int in_select_coll(const Expr *e) {
    const Expr *r0 = e->sub ? e->sub->res0 : NULL;
    return r0 ? compare_collation(e->a, r0) : e->coll;
}

struct InCache *in_set_new(EvalCtx *ctx, const Expr *left, const Expr *col, const Value *vals, size_t n, int coll) {
    struct InCache *c = arena_alloc(ctx->arena, sizeof *c);
    in_set_build(ctx, c, left, col, vals, n, coll);
    return c;
}

bool in_set_has(EvalCtx *ctx, const struct InCache *c, const Expr *left, const Expr *col, Value a, int coll) {
    Value r = in_set_probe(ctx, c, left, col, a, coll);
    return r.type == VT_INT && r.u.i;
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
    struct InCache *c = e->in;
    if (c && n >= 8) {
        if (!c->built && c->src == vals && c->n == n) in_set_build(ctx, c, e->a, col, vals, n, coll);
        if (c->built && c->src == vals && c->n == n) {
            *out = negate_if(in_set_probe(ctx, c, e->a, col, a, coll), e->negated);
            return true;
        }
        c->src = vals;
        c->n = n;
        c->built = false;
    }
    bool saw_null = false;
    for (size_t i = 0; i < n; i++) {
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
        int aff = in_affinity(expr_affinity(lx), expr_affinity(q->res[i]));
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
static bool row_compare(EvalCtx *ctx, OpKind op, const Expr *l, const Expr *r, int n, const Expr *raff, Value *out) {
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
        const int coll = compare_collation(lx, rx);
        if (rs.affrow) { /* VALUES rows: both sides take the IN's affinity (SQLite's ephemeral table) */
            int aff = in_affinity(expr_affinity(lx), expr_affinity(rx));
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
    c->slots = arena_alloc_raw(ctx->arena, sizeof *c->slots * cap);
    for (size_t i = 0; i < cap; i++) c->slots[i] = -1;
    c->odd = arena_alloc_raw(ctx->arena, sizeof *c->odd * (s->n + 1));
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
            Value c;
            if (!row_compare(ctx, OP_EQ, e->a, e->args[j], k, e->nargs > 1 ? e->args[e->nargs - 1] : NULL, &c)) return false;
            if (c.type == VT_NULL) saw_null = true;
            else if (c.u.i) {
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
        s.coll[i] = compare_collation(lx[i], s.rx[i]);
    }
    int is = -1;
    struct InCache *c = e->in;
    const bool again = c && c->src == vals && c->n == n;
    if (again && n >= 8) {
        if (!c->built) row_set_build(ctx, c, &s);
        is = row_set_find(ctx, c, &s, lv);
    } else {
        for (size_t r = 0; r < n && is < 1; r++) {
            const int x = row_equal(ctx, &s, lv, r);
            if (x > is) is = x;
        }
    }
    if (c && !again) c->src = vals, c->n = n, c->built = false;
    *out = is == 0 ? v_null() : v_int((is == 1) != e->negated);
    return true;
}

static bool eval_in(EvalCtx *ctx, const Expr *e, Value *out) {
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
            Value *vals = arena_alloc_raw(ctx->arena, sizeof(Value) * (size_t)e->nargs);
            for (int i = 0; i < e->nargs; i++) {
                if (!eval_expr(ctx, e->args[i], &vals[i])) return false;
            }
            in_set_build(ctx, c, e->a, &no_affinity, vals, (size_t)e->nargs, COLL_BINARY);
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

static bool eval_between(EvalCtx *ctx, const Expr *e, Value *out) {
    if (e->rown) { /* (a, b) BETWEEN (x, y) AND (z, w): >= and <= on rows */
        Value x, y;
        if (!row_compare(ctx, OP_GE, e->a, e->b, e->rown, NULL, &x) ||
            !row_compare(ctx, OP_LE, e->a, e->c, e->rown, NULL, &y)) {
            return false;
        }
        *out = negate_if(op_binary(ctx, OP_AND, x, y), e->negated);
        return true;
    }
    Value a, lo, hi;
    if (!eval_expr(ctx, e->a, &a) || !eval_expr(ctx, e->b, &lo) || !eval_expr(ctx, e->c, &hi)) {
        return false;
    }
    Value x = compare_exprs(ctx, OP_GE, e->a, a, e->b, lo, e->coll_lo);
    Value y = compare_exprs(ctx, OP_LE, e->a, a, e->c, hi, e->coll_hi);
    *out = negate_if(op_binary(ctx, OP_AND, x, y), e->negated);
    return true;
}

static bool eval_like(EvalCtx *ctx, const Expr *e, Value *out) {
    Value a, pat, esc = v_null();
    if (!eval_expr(ctx, e->a, &a) || !eval_expr(ctx, e->b, &pat)) return false;
    if (e->c && !eval_expr(ctx, e->c, &esc)) return false;
    if (a.type == VT_NULL || pat.type == VT_NULL || (e->c && esc.type == VT_NULL)) {
        *out = v_null();
        return true;
    }
    a = value_to_text(ctx->arena, a);
    pat = value_to_text(ctx->arena, pat);
    uint32_t esc_cp = 0;
    if (e->c) {
        esc = value_to_text(ctx->arena, esc);
        size_t i = 0;
        esc_cp = utf8_next(esc.u.s, esc.n, &i);
        if (esc.n == 0 || i != esc.n) {
            return db_error(ctx->err, "syntax_error", e->c->off,
                            "ESCAPE expression must be a single character");
        }
    }
    bool m = e->glob ? glob_match(pat.u.s, pat.n, a.u.s, a.n)
                     : like_match(pat.u.s, pat.n, a.u.s, a.n, esc_cp);
    *out = v_int(m != e->negated);
    return true;
}

static bool eval_case(EvalCtx *ctx, const Expr *e, Value *out) {
    Value base = v_null();
    if (e->a && !e->rown && !eval_expr(ctx, e->a, &base)) return false;
    for (int i = 0; i + 1 < e->nargs; i += 2) {
        Value w = v_null();
        if (!e->rown && !eval_expr(ctx, e->args[i], &w)) return false;
        bool hit;
        if (e->rown) { /* CASE (a, b) WHEN (x, y) …: rows compared with = */
            Value r;
            if (!row_compare(ctx, OP_EQ, e->a, e->args[i], e->rown, NULL, &r)) return false;
            hit = r.type == VT_INT && r.u.i;
        } else if (e->a) {
            Value r = compare_exprs(ctx, OP_EQ, e->a, base, e->args[i], w, compare_collation(e->a, e->args[i]));
            hit = r.type == VT_INT && r.u.i;
        } else {
            hit = value_truth(w) == 1;
        }
        if (hit) return eval_expr(ctx, e->args[i + 1], out);
    }
    if (e->b) return eval_expr(ctx, e->b, out);
    *out = v_null();
    return true;
}

/* An operand: literals and the current row's columns without a call. */
static inline bool operand(EvalCtx *ctx, const Expr *e, Value *out) {
    if (e->kind == EX_LITERAL) {
        *out = e->lit;
        return true;
    }
    if (e->kind == EX_COLUMN && e->depth == 0 && ctx->row) {
        if (e->col >= 0) {
            *out = ctx->row[e->col];
            return true;
        }
        if (e->col == -1) {
            *out = v_int(ctx->rowid);
            return true;
        }
    }
    return eval_expr(ctx, e, out);
}

bool eval_expr(EvalCtx *ctx, const Expr *e, Value *out) {
    switch (e->kind) {
    case EX_LITERAL:
        *out = e->lit;
        return true;
    case EX_UNARY: {
        Value a;
        if (!eval_expr(ctx, e->a, &a)) return false;
        *out = op_unary(e->op, a);
        return true;
    }
    case EX_BINARY: {
        Value a, b;
        if (!operand(ctx, e->a, &a)) return false;
        /* short-circuit AND/OR when the left side decides */
        if (e->op == OP_AND && value_truth(a) == 0) {
            *out = v_int(0);
            return true;
        }
        if (e->op == OP_OR && value_truth(a) == 1) {
            *out = v_int(1);
            return true;
        }
        if (!operand(ctx, e->b, &b)) return false;
        if (e->op == OP_PTR || e->op == OP_PTR2) return json_arrow(ctx, e, a, b, e->op == OP_PTR2, out);
        if (a.type == VT_INT && b.type == VT_INT) { /* integer arithmetic without op_binary's conversions */
            int64_t x = a.u.i, y = b.u.i, r;
            switch (e->op) {
            case OP_ADD:
                if (__builtin_add_overflow(x, y, &r)) break;
                *out = v_int(r);
                return true;
            case OP_SUB:
                if (__builtin_sub_overflow(x, y, &r)) break;
                *out = v_int(r);
                return true;
            case OP_MUL:
                if (__builtin_mul_overflow(x, y, &r)) break;
                *out = v_int(r);
                return true;
            case OP_DIV:
                if (y == 0 || (x == INT64_MIN && y == -1)) break;
                *out = v_int(x / y);
                return true;
            case OP_MOD:
                if (y == 0) break;
                *out = v_int(y == -1 ? 0 : x % y);
                return true;
            default: break;
            }
        }
        if (e->op >= OP_EQ && e->op <= OP_GE) compare_affinity(ctx, e, &a, &b);
        if (e->op == OP_CONCAT && a.type != VT_NULL && b.type != VT_NULL) {
            a = value_to_text(ctx->arena, a);
            b = value_to_text(ctx->arena, b);
            if ((size_t)a.n + b.n > MAX_TEXT_BYTES) return text_too_big(ctx, e->off);
        }
        *out = e->coll ? compare_coll(ctx, e->op, a, b, e->coll) : op_binary(ctx, e->op, a, b);
        return true;
    }
    case EX_COLLATE: return eval_expr(ctx, e->a, out);
    case EX_FUNC:
        if (e->win) {
            if (!ctx->win_vals || e->win_slot <= 0) {
                db_error(ctx->err, "misuse_of_aggregate", e->off, "misuse of window function %s()", e->name);
                db_error_hint(ctx->err, "window functions are allowed in the result columns and ORDER BY");
                return false;
            }
            *out = ctx->win_vals[e->win_slot - 1];
            return true;
        }
        if (e->agg || e->agg_out) {
            for (int d = 0; d < e->agg_out && ctx->parent; d++) ctx = ctx->parent; /* (an enclosing query's: aggouter.c) */
            if (!ctx->agg_vals || !e->agg) {
                db_error(ctx->err, "misuse_of_aggregate", e->off, "misuse of aggregate: %s()", e->name);
                db_error_hint(ctx->err, "aggregates are allowed in the SELECT list, HAVING and ORDER BY");
                return false;
            }
            *out = ctx->agg_vals[e->agg - 1];
            return true;
        }
        return call_function(ctx, e, out);
    case EX_COLUMN: {
        const EvalCtx *c = ctx;
        for (int d = 0; d < e->depth && c; d++) c = c->parent;
        if (c && c->row && e->col >= 0) {
            *out = c->row[e->col];
            return true;
        }
        if (c && c->row && e->col == -1) {
            *out = v_int(c->rowid);
            return true;
        }
        if (c && e->depth) { /* (a subquery that is only bound: the enclosing query has no row) */
            *out = v_null();
            return true;
        }
        if (e->table) {
            return db_error(ctx->err, "no_such_column", e->off, "no such column: %s.%s",
                            e->table, e->name);
        }
        return db_error(ctx->err, "no_such_column", e->off, "no such column: %s", e->name);
    }
    case EX_SUBQUERY:
    case EX_EXISTS: {
        const Value *vals;
        size_t n;
        if (!ctx->subquery) return db_error(ctx->err, "syntax_error", e->off, "subqueries are not allowed here");
        if (!ctx->subquery(ctx, e, 1, &vals, &n)) return false;
        if (e->kind == EX_EXISTS) *out = v_int(n > 0);
        else *out = n ? vals[e->subcol] : v_null(); /* (subcol: UPDATE … SET (a, b) = (SELECT …)) */
        return true;
    }
    case EX_ROW: return db_error(ctx->err, "syntax_error", e->off, "row value misused");
    case EX_ROWCMP: return row_compare(ctx, e->op, e->a, e->b, e->rown, NULL, out);
    case EX_STAR:
        return db_error(ctx->err, "syntax_error", e->off, "no tables specified");
    case EX_IN: return eval_in(ctx, e, out);
    case EX_BETWEEN: return eval_between(ctx, e, out);
    case EX_LIKE: return eval_like(ctx, e, out);
    case EX_MATCH: {
        Value q;
        if (!e->fts || !ctx->row) {
            return db_error(ctx->err, "syntax_error", e->off, "unable to use function MATCH in the requested context");
        }
        if (!eval_expr(ctx, e->b, &q)) return false;
        return fts_match_row(ctx, e->fts, ctx->row + e->a->col, q, out);
    }
    case EX_FTS_AUX: return fts_aux_eval(ctx, e, out);
    case EX_CASE: return eval_case(ctx, e, out);
    case EX_CAST: {
        Value a;
        if (!eval_expr(ctx, e->a, &a)) return false;
        *out = value_cast(ctx->arena, a, (Affinity)e->cast_aff);
        return true;
    }
    }
    return db_error(ctx->err, "internal_error", e->off, "unknown expression kind");
}
