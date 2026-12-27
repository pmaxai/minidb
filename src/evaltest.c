/* Conditions: whether an expression is true, found out without its value.
 * Where only that is asked for (WHERE, ON, HAVING, FILTER, CASE WHEN,
 * iif), a side of AND, OR and BETWEEN that can change nothing any more is
 * not computed - also behind a NULL, which as a value would still need
 * the other side (NULL AND 0 is 0). It may fail, or take long. As SQLite's
 * sqlite3ExprIfTrue and sqlite3ExprIfFalse. */
#include "eval.h"

/* a BETWEEN b AND c, NULL counting as `null`. */
static bool between_test(EvalCtx *ctx, const Expr *e, bool null, bool *yes) {
    Value a, lo, hi;
    if (!eval_expr(ctx, e->a, &a) || !eval_expr(ctx, e->b, &lo)) return false;
    const Value x = compare_exprs(ctx, OP_GE, e->a, a, e->b, lo, e->coll_lo);
    *yes = x.type == VT_NULL ? null : x.u.i;
    if (!*yes) return true;
    if (!eval_expr(ctx, e->c, &hi)) return false;
    const Value y = compare_exprs(ctx, OP_LE, e->a, a, e->c, hi, e->coll_hi);
    *yes = y.type == VT_NULL ? null : y.u.i;
    return true;
}

/* x IS [NOT] TRUE/FALSE (the parser's (x AND 1) IS 1): x, or NULL. */
static const Expr *truth_of(const Expr *e) {
    const Expr *l = e->a, *r = e->b;
    if (!r || r->kind != EX_LITERAL || !r->truefalse || r->lit.type != VT_INT) return NULL;
    if (l->kind != EX_BINARY || l->op != OP_AND || l->b->kind != EX_LITERAL || !l->b->truefalse) return NULL;
    return l->b->lit.type == VT_INT && l->b->lit.u.i == 1 ? l->a : NULL;
}

bool eval_test(EvalCtx *ctx, const Expr *e, bool null, bool *yes) {
    if (e->kind == EX_BINARY) {
        const Expr *x;
        if (e->op == OP_AND || e->op == OP_OR) {
            if (e->b->kind == EX_LITERAL && value_truth(e->b->lit) == (e->op == OP_OR)) { /* x OR 1, x AND 0 */
                *yes = e->op == OP_OR;
                return true;
            }
            if (!eval_test(ctx, e->a, null, yes)) return false;
            return *yes == (e->op == OP_OR) || eval_test(ctx, e->b, null, yes);
        }
        if ((e->op == OP_IS || e->op == OP_ISNOT) && (x = truth_of(e))) {
            const bool is = e->b->lit.u.i != 0; /* (NULL is neither true nor false) */
            if (!eval_test(ctx, x, !is, yes)) return false;
            *yes = (*yes == is) == (e->op == OP_IS);
            return true;
        }
    } else if (e->kind == EX_UNARY && e->op == OP_NOT) {
        if (!eval_test(ctx, e->a, !null, yes)) return false;
        *yes = !*yes;
        return true;
    } else if (e->kind == EX_BETWEEN && !e->rown) {
        if (!between_test(ctx, e, null != e->negated, yes)) return false;
        *yes = *yes != e->negated;
        return true;
    }
    Value v;
    if (!eval_expr(ctx, e, &v)) return false;
    const int t = value_truth(v);
    *yes = t < 0 ? null : t;
    return true;
}
