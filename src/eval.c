#include "eval_int.h"
#include "aggregate.h"
#include "fts_match.h"
#include "func_json.h"
#include "inset.h"
#include "textutil.h"
#include "util.h"

#include <math.h>
#include <string.h>

static Value arith(OpKind op, Value a, Value b) {
    a = value_to_numeric(a);
    b = value_to_numeric(b);
    if (a.type == VT_INT && b.type == VT_INT) {
        int64_t x = a.u.i, y = b.u.i, r;
        switch (op) {
        case OP_ADD:
            if (!__builtin_add_overflow(x, y, &r)) return v_int(r);
            return v_result((double)x + (double)y);
        case OP_SUB:
            if (!__builtin_sub_overflow(x, y, &r)) return v_int(r);
            return v_result((double)x - (double)y);
        case OP_MUL:
            if (!__builtin_mul_overflow(x, y, &r)) return v_int(r);
            return v_result((double)x * (double)y);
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
    case OP_ADD: return v_result(x + y);
    case OP_SUB: return v_result(x - y);
    case OP_MUL: return v_result(x * y);
    case OP_DIV: return y == 0.0 ? v_null() : v_result(x / y);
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

/* Affinity of an expression: a column's affinity (a column without a type
 * has BLOB affinity, AFF_NONE), CAST's target, COLLATE's operand's, else
 * NO_AFFINITY. */
static int expr_affinity(const Expr *e) {
    if (e->kind == EX_COLUMN || e->kind == EX_LOOKUP) return e->aff;
    if (e->kind == EX_FTS_AUX && e->fts_fn == FTS_FN_RANK) return AFF_NUMERIC; /* (SQLite declares it "rank HIDDEN", which reads as a type) */
    if (e->kind == EX_LITERAL) return e->of_rowid ? AFF_INTEGER : NO_AFFINITY;
    if (e->kind == EX_CAST) return e->cast_aff;
    if (e->kind == EX_COLLATE) return expr_affinity(e->a); /* (SQLite: COLLATE keeps its operand's) */
    /* (SELECT …): its first result column's, known once it ran */
    if (e->kind == EX_SUBQUERY && e->sub && e->sub->res0) return expr_affinity(e->sub->res0);
    return NO_AFFINITY;
}

int expr_affinity_of(const Expr *e) { return expr_affinity(e); }

/* What it does to the values (as OP_Eq): numbers alone stay as they are;
 * if one is a text, a numeric affinity makes texts numbers and a text
 * affinity makes numbers texts, on both sides. */
void compare_affinity_of(EvalCtx *ctx, int fa, int fb, Value *a, Value *b) {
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
    if (e->a->ndigits && b->type == VT_TEXT && a->type == VT_INT && a->u.i == e->a->digits_of) *a = v_text(e->a->digits, e->a->ndigits);
    if (e->b->ndigits && a->type == VT_TEXT && b->type == VT_INT && b->u.i == e->b->digits_of) *b = v_text(e->b->digits, e->b->ndigits);
    compare_affinity_of(ctx, expr_affinity(e->a), expr_affinity(e->b), a, b);
}

void compare_digits(Expr *e) {
    Expr *side[2] = {e->a, e->b};
    for (int i = 0; i < 2; i++) {
        Expr *n = side[i];
        if (n->kind != EX_LITERAL || n->lit.type != VT_INT || in_affinity(expr_affinity(e->a), expr_affinity(e->b)) != AFF_TEXT) continue;
        n->digits_of = n->lit.u.i;
        n->ndigits = (unsigned char)fmt_i64(n->digits, n->lit.u.i);
    }
}

Value compare_coll(EvalCtx *ctx, OpKind op, Value a, Value b, int coll) {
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

Value compare_exprs(EvalCtx *ctx, OpKind op, const Expr *ea, Value a, const Expr *eb, Value b, int coll) {
    compare_affinity_of(ctx, expr_affinity(ea), expr_affinity(eb), &a, &b);
    return compare_coll(ctx, op, a, b, coll);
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

bool like_values(EvalCtx *ctx, Value a, Value pat, const Value *escape, bool glob, uint32_t off, Value *out) {
    uint32_t esc_cp = 0;
    if (escape && escape->type != VT_NULL) { /* (looked at first: an error also where the answer is NULL) */
        const Value esc = value_to_nul(value_to_text(ctx->arena, *escape));
        size_t i = 0;
        if (esc.n) esc_cp = utf8_next(esc.u.s, esc.n, &i);
        if (esc.n == 0 || i != esc.n) return db_error(ctx->err, "syntax_error", off, "ESCAPE expression must be a single character");
    }
    if (a.type == VT_NULL || pat.type == VT_NULL || (escape && escape->type == VT_NULL)) {
        *out = v_null();
        return true;
    }
    a = value_to_text(ctx->arena, a);
    pat = value_to_text(ctx->arena, pat);
    *out = v_int(glob ? glob_match(pat.u.s, pat.n, a.u.s, a.n) : like_match(pat.u.s, pat.n, a.u.s, a.n, esc_cp));
    return true;
}

static bool eval_like(EvalCtx *ctx, const Expr *e, Value *out) {
    Value a, pat, esc = v_null();
    if (!eval_expr(ctx, e->a, &a) || !eval_expr(ctx, e->b, &pat)) return false;
    if (e->c && !eval_expr(ctx, e->c, &esc)) return false;
    if (!like_values(ctx, a, pat, e->c ? &esc : NULL, e->glob, e->c ? e->c->off : e->off, out)) return false;
    *out = negate_if(*out, e->negated);
    return true;
}

static bool eval_case(EvalCtx *ctx, const Expr *e, Value *out) {
    Value base = v_null();
    if (e->a && !e->rown && !eval_expr(ctx, e->a, &base)) return false;
    for (int i = 0; i + 1 < e->nargs; i += 2) {
        Value w;
        bool hit;
        if (e->rown) { /* CASE (a, b) WHEN (x, y) …: rows compared with = */
            Value r;
            if (!row_compare(ctx, OP_EQ, e->a, e->args[i], e->rown, NULL, &r)) return false;
            hit = r.type == VT_INT && r.u.i;
        } else if (e->a) {
            if (!eval_expr(ctx, e->args[i], &w)) return false;
            Value r = compare_exprs(ctx, OP_EQ, e->a, base, e->args[i], w, compare_collation(e->a, e->args[i]));
            hit = r.type == VT_INT && r.u.i;
        } else if (!eval_test(ctx, e->args[i], false, &hit)) {
            return false;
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
            *out = ctx->no_row ? v_null() : v_int(ctx->rowid);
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
        *out = e->op == OP_PLAIN ? json_plain(ctx->arena, a) : op_unary(e->op, a);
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
            if (e->json_arg) { /* (what it collected itself is JSON, a value of another row only its text) */
                const AggKind k = aggregate_kind(e);
                if (k != AGG_JSON_ARRAY && k != AGG_JSON_OBJECT) *out = json_plain(ctx->arena, *out);
                else if (out->type == VT_TEXT) json_mark(out->u.s);
            }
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
            *out = c->no_row ? v_null() : v_int(c->rowid);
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
    case EX_LOOKUP: return dim_value(ctx, e, out);
    case EX_CAST: {
        Value a;
        if (!eval_expr(ctx, e->a, &a)) return false;
        *out = value_cast(ctx->arena, a, (Affinity)e->cast_aff);
        return true;
    }
    }
    return db_error(ctx->err, "internal_error", e->off, "unknown expression kind");
}

bool eval_quiet(EvalCtx *ctx, const Expr *e, Value *out) {
    DbError *was = ctx->err, dropped;
    db_error_none(&dropped);
    ctx->err = &dropped;
    const bool ok = eval_expr(ctx, e, out);
    ctx->err = was;
    return ok;
}
