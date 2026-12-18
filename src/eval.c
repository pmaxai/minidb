#include "eval.h"
#include "catalog.h"
#include "functions.h"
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
    a = value_to_numeric(a);
    b = value_to_numeric(b);
    bool real = a.type == VT_REAL || b.type == VT_REAL;
    int64_t x = value_as_int(a), y = value_as_int(b);
    if (y == 0) return v_null();
    int64_t r = (y == -1) ? 0 : x % y;
    return real ? v_real((double)r) : v_int(r);
}

static Value bitop(OpKind op, Value a, Value b) {
    int64_t x = value_as_int(a), y = value_as_int(b);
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
    case OP_BITNOT: return v_int(~value_as_int(a));
    default: break;
    }
    return v_null();
}

static Affinity expr_affinity(const Expr *e) {
    return e->kind == EX_COLUMN ? (Affinity)e->aff : AFF_NONE;
}

static bool is_numeric_aff(Affinity a) {
    return a == AFF_NUMERIC || a == AFF_INTEGER || a == AFF_REAL;
}

/* SQLite's comparison affinity: a numeric column side converts the other
 * side to a number; a text column side converts a side without affinity
 * to text. */
static void compare_affinity(EvalCtx *ctx, const Expr *e, Value *a, Value *b) {
    Affinity fa = expr_affinity(e->a), fb = expr_affinity(e->b);
    if (is_numeric_aff(fa) && !is_numeric_aff(fb)) {
        *b = apply_affinity(ctx->arena, *b, AFF_NUMERIC);
    } else if (is_numeric_aff(fb) && !is_numeric_aff(fa)) {
        *a = apply_affinity(ctx->arena, *a, AFF_NUMERIC);
    } else if (fa == AFF_TEXT && fb == AFF_NONE) {
        *b = apply_affinity(ctx->arena, *b, AFF_TEXT);
    } else if (fb == AFF_TEXT && fa == AFF_NONE) {
        *a = apply_affinity(ctx->arena, *a, AFF_TEXT);
    }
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
        if (!eval_expr(ctx, e->a, &a)) return false;
        /* short-circuit AND/OR when the left side decides */
        if (e->op == OP_AND && value_truth(a) == 0) {
            *out = v_int(0);
            return true;
        }
        if (e->op == OP_OR && value_truth(a) == 1) {
            *out = v_int(1);
            return true;
        }
        if (!eval_expr(ctx, e->b, &b)) return false;
        if (e->op >= OP_EQ && e->op <= OP_GE) compare_affinity(ctx, e, &a, &b);
        *out = op_binary(ctx, e->op, a, b);
        return true;
    }
    case EX_FUNC: return call_function(ctx, e, out);
    case EX_COLUMN:
        if (ctx->row && e->col >= 0) {
            *out = ctx->row[e->col];
            return true;
        }
        if (ctx->row && e->col == -1) {
            *out = v_int(ctx->rowid);
            return true;
        }
        if (e->table) {
            return db_error(ctx->err, "no_such_column", e->off, "no such column: %s.%s",
                            e->table, e->name);
        }
        return db_error(ctx->err, "no_such_column", e->off, "no such column: %s", e->name);
    case EX_STAR:
        return db_error(ctx->err, "syntax_error", e->off, "no tables specified");
    }
    return db_error(ctx->err, "internal_error", e->off, "unknown expression kind");
}
