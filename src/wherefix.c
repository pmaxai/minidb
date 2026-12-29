/* What is fixed in a condition goes before it is planned: applications send
 * one text for many cases, WHERE (? IS NULL OR cat = ?) AND a = coalesce(?, a),
 * and with the values in place most of it says nothing more. What is left can
 * use an index, a column's copy, or the vectors of the rows that pass.
 *
 * The condition is bound, so its names are known to be right; subqueries bind
 * when they first run, so one that goes is bound first (check_unrun). Nodes
 * are copied, never written: another place may show the same ones.
 * Memory: the statement's arena. */
#include "aggregate.h"
#include "exec_int.h"
#include "func_json.h"
#include "functions.h"
#include "inset.h"

#include <string.h>

typedef struct Fix {
    EvalCtx *ctx;
    int in_or;   /* below an OR, a NOT …, which may go */
    bool failed; /* (ctx->err says why) */
} Fix;

enum { UNKNOWN = 2 };

static Expr *literal(const Fix *f, const Expr *at, Value v) {
    Expr *e = arena_alloc(f->ctx->arena, sizeof *e);
    e->kind = EX_LITERAL;
    e->off = at->off;
    e->end = at->end;
    e->lit = v;
    e->konst = true;
    return e;
}

/* Does e read no row, of this query and of those around it, but for
 * subqueries (*subs)? */
static bool no_row(const Expr *e, bool *subs) {
    if (!e || e->konst) return true;
    if (e->kind == EX_COLUMN || e->kind == EX_STAR || e->kind == EX_MATCH || e->kind == EX_FTS_AUX) return false;
    if (e->win || e->agg || e->agg_out || (e->kind == EX_FUNC && (!e->fdef || e->fdef->nondet))) return false;
    if (e->sub) *subs = true;
    if (!no_row(e->a, subs) || !no_row(e->b, subs) || !no_row(e->c, subs)) return false;
    for (int i = 0; i < e->nargs; i++) {
        if (!no_row(e->args[i], subs)) return false;
    }
    return true;
}

static bool subs_alone(const Expr *e) {
    if (!e) return true;
    if (e->sub && (e->sub->correlated || e->sub->no_memo)) return false;
    if (!subs_alone(e->a) || !subs_alone(e->b) || !subs_alone(e->c)) return false;
    for (int i = 0; i < e->nargs; i++) {
        if (!subs_alone(e->args[i])) return false;
    }
    return true;
}

/* e's value, if it is the same for the whole statement (an error in it is
 * left to the rows). */
static bool fixed_value(Fix *f, Expr *e, Value *v) {
    bool subs = false;
    const Db *db = f->ctx->db;
    if (!no_row(e, &subs)) return false;
    DbError *saved = f->ctx->err, scratch = {0};
    if (subs) {
        if (!db || db->dry || db->plan || db->changing) return false;
        if (!f->in_or) f->ctx->err = &scratch; /* (it is still there, to say so itself) */
        const bool ok = check_unrun(f->ctx, e);
        f->ctx->err = saved;
        if (!ok && f->in_or) f->failed = true;
        if (!ok || !subs_alone(e)) return false;
    }
    f->ctx->err = &scratch;
    const bool ok = eval_expr(f->ctx, e, v);
    f->ctx->err = saved;
    return ok;
}

/* 1, 0, -1 (NULL), UNKNOWN; lax: NULL is as good as 0. */
static int truth(const Expr *e, bool lax) {
    if (e->kind != EX_LITERAL) return UNKNOWN;
    const int t = value_truth(e->lit);
    return t < 0 && lax ? 0 : t;
}

/* e goes, and at is what there is instead. */
static Expr *instead(Fix *f, Expr *e, Expr *at) {
    if (!check_unrun(f->ctx, e)) f->failed = true;
    return at;
}

static Expr *fix(Fix *f, Expr *e, bool lax);

static Expr *fix_logic(Fix *f, Expr *e, bool lax) {
    const bool or = e->op == OP_OR;
    f->in_or += or;
    Expr *a = fix(f, e->a, lax);
    const int ta = truth(a, lax);
    if (!f->failed && ta == or) {
        f->in_or -= or;
        return instead(f, e, literal(f, e, v_int(or)));
    }
    Expr *b = fix(f, e->b, lax);
    f->in_or -= or;
    if (f->failed) return e;
    const int tb = truth(b, lax);
    if (tb == or) return instead(f, e, literal(f, e, v_int(or)));
    if (ta == !or) return b;
    if (tb == !or) return a;
    if (a == e->a && b == e->b) return e;
    Expr *x = arena_alloc(f->ctx->arena, sizeof *x);
    *x = *e;
    x->a = a;
    x->b = b;
    return x;
}

static bool inverse(OpKind op, OpKind *inv) {
    static const OpKind pairs[][2] = {{OP_EQ, OP_NE}, {OP_IS, OP_ISNOT}, {OP_LT, OP_GE}, {OP_GT, OP_LE}};
    for (int i = 0; i < 4; i++) {
        for (int j = 0; j < 2; j++) {
            if (op == pairs[i][j]) return *inv = pairs[i][!j], true;
        }
    }
    return false;
}

static Expr *fix_not(Fix *f, Expr *e, bool lax) {
    f->in_or++;
    Expr *a = fix(f, e->a, false);
    f->in_or--;
    if (f->failed) return e;
    const int t = truth(a, false);
    if (t != UNKNOWN) return literal(f, e, t < 0 && !lax ? v_null() : v_int(t == 0));
    OpKind inv = OP_NONE;
    const bool turn = a->kind == EX_BINARY && inverse(a->op, &inv);
    if (!turn && a == e->a) return e;
    Expr *x = arena_alloc(f->ctx->arena, sizeof *x);
    *x = turn ? *a : *e;
    if (turn) x->op = inv;
    else x->a = a;
    return x;
}

/* CASE WHEN c THEN x … ELSE y END, iif(c, x, y): the first arms, as long as
 * their conditions are fixed. */
static Expr *fix_arms(Fix *f, Expr *e, bool lax) {
    const bool func = e->kind == EX_FUNC;
    const int n = e->nargs / 2 * 2;
    Expr *last = func ? (e->nargs % 2 ? e->args[n] : NULL) : e->b;
    f->in_or++;
    int i = 0;
    Expr *hit = NULL;
    for (; i < n && !hit; i += 2) {
        const int t = truth(fix(f, e->args[i], true), true);
        if (f->failed || t == UNKNOWN) break;
        if (t == 1) hit = e->args[i + 1];
    }
    if (!f->failed && (hit || i == n)) {
        Expr *x = hit ? hit : last ? last : literal(f, e, v_null());
        e = instead(f, e, f->failed ? x : fix(f, x, lax));
    }
    f->in_or--;
    return e;
}

static bool named(const Expr *e, const char *name) { return strcmp(e->fdef->name, name) == 0; }

/* An operand coalesce(5, a) is 5: neither has an affinity, and the
 * comparison knows its collation. */
static Expr *fix_operand(Fix *f, Expr *e) {
    if (!e || e->kind != EX_FUNC || e->konst || !e->fdef || e->win || e->has_coll || !(named(e, "coalesce") || named(e, "ifnull"))) return e;
    for (int i = 0; i < e->nargs; i++) {
        Value v;
        if (!e->args[i]->konst || !fixed_value(f, e->args[i], &v)) return e;
        if (v.type != VT_NULL) return instead(f, e, literal(f, e, v));
    }
    return e;
}

/* a = coalesce(NULL, a): a is not NULL. */
static Expr *fix_own(Fix *f, Expr *e, const Expr *col, const Expr *func) {
    Value v;
    if (e->op != OP_EQ || !col || !func || col->kind != EX_COLUMN || func->kind != EX_FUNC || func->nargs != 2 || !func->fdef || func->win) return e;
    const Expr *own = func->args[1];
    if (!(named(func, "coalesce") || named(func, "ifnull")) || own->kind != EX_COLUMN || own->depth != col->depth || own->col != col->col) return e;
    if (!func->args[0]->konst || !fixed_value(f, func->args[0], &v) || v.type != VT_NULL) return e;
    Expr *x = arena_alloc(f->ctx->arena, sizeof *x);
    *x = *e;
    x->op = OP_ISNOT;
    x->a = col == e->a ? e->a : e->b;
    x->b = literal(f, e, v_null());
    return x;
}

static Expr *fix(Fix *f, Expr *e, bool lax) {
    if (f->failed || e->kind == EX_LITERAL || e->kind == EX_COLUMN) return e;
    if (e->kind == EX_BINARY && (e->op == OP_AND || e->op == OP_OR)) return fix_logic(f, e, lax);
    if (e->kind == EX_UNARY && e->op == OP_NOT) return fix_not(f, e, lax);
    if (e->kind == EX_CASE && !e->a && !e->rown) return fix_arms(f, e, lax);
    if (e->kind == EX_FUNC && e->fdef && !e->win && !e->konst) {
        if (named(e, "iif") || named(e, "if")) return fix_arms(f, e, lax);
        if (named(e, "likely") || named(e, "unlikely") || named(e, "likelihood")) return fix(f, e->args[0], lax);
    }
    Value v;
    if (fixed_value(f, e, &v)) {
        const int t = value_truth(v);
        return literal(f, e, t < 0 && !lax ? v_null() : v_int(t == 1));
    }
    OpKind op;
    if (f->failed || e->kind != EX_BINARY || !inverse(e->op, &op)) return e;
    Expr *a = fix_operand(f, e->a), *b = fix_operand(f, e->b), *x;
    if (a == e->a && b == e->b && !lax) return e; /* (NOT (a = a) is NULL for a NULL) */
    if (a == e->a && b == e->b) {
        x = fix_own(f, e, a, b);
        return x == e ? fix_own(f, e, b, a) : x;
    }
    x = arena_alloc(f->ctx->arena, sizeof *x);
    *x = *e;
    x->a = a;
    x->b = b;
    x->konst = a->konst && b->konst;
    return x;
}

/* ---- values of subqueries ---- */

static bool has_sub(const Expr *e) {
    if (!e || e->sub) return e != NULL;
    if (has_sub(e->a) || has_sub(e->b) || has_sub(e->c)) return true;
    for (int i = 0; i < e->nargs; i++) {
        if (has_sub(e->args[i])) return true;
    }
    return false;
}

/* Does a comparison with something of affinity a treat what has affinity b as
 * it does a value that has none? */
static bool as_a_value(int a, int b) {
    const int with = in_affinity(a, b), without = in_affinity(a, -1);
    return with == without || (is_numeric_aff(with) && is_numeric_aff(without));
}

/* An operand x of a comparison as the number or text that it is for the whole
 * statement, x > (SELECT avg(a) FROM t) * 2, for all that looks for a
 * constant. other: the affinity of what it is compared with, NONE_ASKED if
 * none counts. */
enum { NONE_ASKED = -3 };

static Expr *settled(Fix *f, Expr *e, int other) {
    if (!e || e->konst || e->rown || e->subcol || !has_sub(e)) return e;
    Value v;
    if (fixed_value(f, e, &v) && !json_is_marked(v)) { /* (its affinity is known now that it is bound) */
        if (other != NONE_ASKED && !as_a_value(other, expr_affinity_of(e))) return e;
        e = literal(f, e, value_copy(f->ctx->arena, v));
        e->asked = true;
        return e;
    }
    if (e->kind != EX_BINARY || e->op < OP_ADD || e->op > OP_CONCAT) return e;
    Expr *a = settled(f, e->a, NONE_ASKED), *b = settled(f, e->b, NONE_ASKED);
    if (a == e->a && b == e->b) return e;
    Expr *x = arena_alloc(f->ctx->arena, sizeof *x);
    *x = *e;
    x->a = a;
    x->b = b;
    return x;
}

/* A value has no collation; a column of a subquery that it was had one, if
 * only BINARY: the comparison of now with other keeps that of was. */
static Expr *collated(Fix *f, Expr *now, const Expr *was, const Expr *other, bool left) {
    if (now == was) return now;
    const int coll = left ? compare_collation(was, other) : compare_collation(other, was);
    if ((left ? compare_collation(now, other) : compare_collation(other, now)) == coll) return now;
    Expr *x = arena_alloc(f->ctx->arena, sizeof *x);
    *x = *now;
    x->as_col = true;
    return (left ? compare_collation(x, other) : compare_collation(other, x)) == coll ? x : (Expr *)was;
}

/* e with such operands in its comparisons. */
static Expr *settle(Fix *f, Expr *e) {
    if (!e || f->failed || !has_sub(e)) return e;
    Expr to = *e;
    if (e->kind == EX_UNARY && e->op == OP_NOT) {
        to.a = settle(f, e->a);
    } else if (e->kind == EX_BINARY && (e->op == OP_AND || e->op == OP_OR)) {
        to.a = settle(f, e->a);
        to.b = settle(f, e->b);
    } else if (e->kind == EX_BINARY && ((e->op >= OP_EQ && e->op <= OP_GE))) {
        to.a = collated(f, settled(f, e->a, expr_affinity_of(e->b)), e->a, e->b, true);
        to.b = collated(f, settled(f, e->b, expr_affinity_of(e->a)), e->b, to.a, false);
    } else if (e->kind == EX_BETWEEN && !e->rown) {
        to.b = collated(f, settled(f, e->b, expr_affinity_of(e->a)), e->b, e->a, false);
        to.c = collated(f, settled(f, e->c, expr_affinity_of(e->a)), e->c, e->a, false);
    } else if (e->kind == EX_LIKE || e->kind == EX_MATCH) {
        to.b = settled(f, e->b, NONE_ASKED);
    } else if (e->kind == EX_IN && !e->sub && !e->rown) {
        bool any = false;
        to.args = arena_alloc(f->ctx->arena, sizeof *to.args * (size_t)(e->nargs + 1));
        for (int i = 0; i < e->nargs; i++) {
            to.args[i] = settled(f, e->args[i], NONE_ASKED); /* (what is left of IN has the say) */
            any = any || to.args[i] != e->args[i];
        }
        if (!any) return e;
        to.in = arena_alloc(f->ctx->arena, sizeof *to.in);
    } else {
        return e;
    }
    if (to.a == e->a && to.b == e->b && to.c == e->c && to.args == e->args) return e;
    Expr *x = arena_alloc(f->ctx->arena, sizeof *x);
    *x = to;
    return x;
}

bool where_fix(EvalCtx *ctx, Expr **w) {
    if (!*w) return true;
    Fix f = {.ctx = ctx};
    Select *s = ctx->sel;
    const bool was = s && s->agg_barred; /* (UPDATE and DELETE: no SELECT) */
    if (s) s->agg_barred = true; /* (there are no groups yet) */
    Expr *e = fix(&f, *w, true);
    f.in_or = 0; /* (an error stays where it is) */
    e = settle(&f, e);
    if (s) s->agg_barred = was;
    if (f.failed) return false;
    *w = truth(e, true) == 1 ? NULL : e;
    return true;
}
