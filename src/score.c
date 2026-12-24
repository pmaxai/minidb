/* Scores made of a distance or a rank: see the declarations of score_* in
 * exec_int.h. */
#include "aggregate.h"
#include "exec_int.h"
#include "functions.h"

#include <math.h>
#include <string.h>

static bool eval_number(EvalCtx *ctx, const Expr *e, double *k) {
    DbError *saved = ctx->err, scratch = {0};
    Value v;
    ctx->err = &scratch;
    const bool ok = eval_expr(ctx, e, &v);
    ctx->err = saved;
    if (!ok || (v.type != VT_INT && v.type != VT_REAL)) return false;
    *k = v.type == VT_INT ? (double)v.u.i : v.u.r;
    return isfinite(*k);
}

static double apply(const ScoreStep *p, double x) {
    switch (p->op) {
    case OP_NEG: return -x;
    case OP_ADD: return x + p->k;
    case OP_SUB: return p->left ? p->k - x : x - p->k;
    case OP_MUL: return x * p->k;
    case OP_NONE: { /* (as the SQL function but for a last bit next to a tie) */
        const double ten = pow(10, p->k < 0 ? 0 : p->k > 15 ? 15 : trunc(p->k));
        return round(x * ten) / ten;
    }
    default: return p->left ? p->k / x : x / p->k;
    }
}

/* [*lo, *hi] holds every value of e: a constant divided by it falls (or
 * rises) as it grows only where 0 is not among them. */
static bool walk(EvalCtx *ctx, const Expr *e, int depth, Score *s, double *lo, double *hi) {
    if (e->kind == EX_FTS_AUX) {
        *lo = -INFINITY, *hi = INFINITY;
        s->in = e;
        return true;
    }
    if (e->kind == EX_FUNC && !e->win && e->fdef && e->nargs == 2 && strncmp(e->fdef->name, "vec_distance_", 13) == 0) {
        *lo = 0, *hi = INFINITY;
        s->in = e;
        return true;
    }
    if (e->kind == EX_FUNC && e->agg && !e->agg_out && !e->win && e->nargs == 1 && !s->agg) {
        const AggKind kind = aggregate_kind(e);
        if (kind != AGG_MIN && kind != AGG_MAX) return false;
        s->agg = e;
        return walk(ctx, e->args[0], depth, s, lo, hi);
    }
    if (depth == SCORE_STEPS) return false;
    ScoreStep p = {.op = e->op};
    const Expr *x, *k = NULL;
    if (e->kind == EX_UNARY && e->op == OP_NEG) {
        x = e->a;
    } else if (e->kind == EX_BINARY && e->op >= OP_ADD && e->op <= OP_DIV && e->a->konst != e->b->konst) {
        p.left = e->a->konst;
        x = p.left ? e->b : e->a;
        k = p.left ? e->a : e->b;
    } else if (e->kind == EX_FUNC && !e->win && e->fdef && strcmp(e->fdef->name, "round") == 0 && (e->nargs == 1 || e->args[1]->konst)) {
        p.op = OP_NONE;
        x = e->args[0];
        if (e->nargs == 2) k = e->args[1];
    } else {
        return false;
    }
    if (!walk(ctx, x, depth + 1, s, lo, hi)) return false;
    if (k && !eval_number(ctx, k, &p.k)) return false;
    if (p.op == OP_NONE) {
        *lo = *lo >= 1 ? *lo / 2 : *lo >= 0 ? 0 : -INFINITY;
        *hi = *hi <= -1 ? *hi / 2 : *hi <= 0 ? 0 : INFINITY;
    } else {
        if ((p.op == OP_MUL || p.op == OP_DIV) && p.k == 0) return false;
        const bool under = p.op == OP_DIV && p.left;
        if (under && !(*lo > 0)) return false;
        const bool falls = p.op == OP_NEG || (p.op == OP_SUB && p.left) || (under ? p.k > 0 : (p.op == OP_MUL || p.op == OP_DIV) && p.k < 0);
        const double a = apply(&p, *lo), b = apply(&p, *hi);
        *lo = falls ? b : a;
        *hi = falls ? a : b;
        s->down ^= falls;
        if (isnan(*lo) || isnan(*hi)) return false;
    }
    s->step[s->n++] = p;
    return true;
}

bool score_of(EvalCtx *ctx, const Expr *e, Score *s) {
    double lo, hi;
    *s = (Score){0};
    return walk(ctx, e, 0, s, &lo, &hi);
}

bool score_steps_same(const Score *a, const Score *b) {
    if (a->n != b->n) return false;
    for (int i = 0; i < a->n; i++) {
        if (a->step[i].op != b->step[i].op || a->step[i].left != b->step[i].left || a->step[i].k != b->step[i].k) return false;
    }
    return true;
}

bool score_below(const Score *s, OpKind op, double c, double *below) {
    if (s->down ? op != OP_GT && op != OP_GE : op != OP_LT && op != OP_LE) return false;
    double x = c;
    for (int i = s->n; i-- > 0;) {
        const ScoreStep *p = &s->step[i];
        switch (p->op) {
        case OP_NEG: x = -x; break;
        case OP_ADD: x -= p->k; break;
        case OP_SUB: x = p->left ? p->k - x : x + p->k; break;
        case OP_MUL: x /= p->k; break;
        case OP_DIV:
            if (!p->left) x *= p->k;
            else if (x == 0 || (x < 0) != (p->k < 0)) return false; /* (what it divides is above 0: every value passes, or none) */
            else x = p->k / x;
            break;
        case OP_NONE: break; /* round(): what passes lies at most half its last digit above, found below */
        default: return false;
        }
    }
    if (!s->n) {
        *below = x;
        return true;
    }
    /* the way back is rounded: a little more, until that value itself does
     * not pass, so that none above it does */
    double more = 1e-15 * (fabs(x) + 1), slack = 0;
    for (int i = 0; i < s->n; i++) {
        if (s->step[i].op == OP_NONE) slack = 1e-12 * (fabs(x) + 1);
    }
    for (int tries = 0; tries < 40; tries++, more *= 4) {
        const double b = x + more;
        double y = b;
        for (int i = 0; i < s->n; i++) y = apply(&s->step[i], y);
        if (s->down ? op == OP_GT ? !(y > c) : !(y >= c) : op == OP_LT ? !(y < c) : !(y <= c)) {
            *below = b + slack;
            return isfinite(b);
        }
    }
    return false;
}

const Expr *score_per_row(Arena *a, const Expr *e, const Expr *agg) {
    if (!agg) return e;
    if (e == agg) return e->args[0];
    Expr *x = arena_alloc(a, sizeof *x);
    *x = *e;
    x->cache = NULL;
    if (e->kind == EX_FUNC) { /* round() */
        x->args = arena_alloc(a, sizeof(Expr *) * (size_t)e->nargs);
        memcpy(x->args, e->args, sizeof(Expr *) * (size_t)e->nargs);
        x->args[0] = (Expr *)score_per_row(a, e->args[0], agg);
    } else if (e->kind == EX_BINARY && e->a->konst) {
        x->b = (Expr *)score_per_row(a, e->b, agg);
    } else {
        x->a = (Expr *)score_per_row(a, e->a, agg);
    }
    return x;
}
