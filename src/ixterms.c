/* Conditions of WHERE on one table, and what they do for its indexes
 * (ixpick.c). */
#include "ixpick_int.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const Expr *bare(const Expr *e) { /* (the comparison has its collation) */
    while (e->kind == EX_COLLATE) e = e->a;
    return e;
}

/* e as a side of the condition x that depends on the row: a column, or
 * with exprs any expression. */
bool ix_own_side(const Expr *e, const Table *t, bool exprs, Term *x) {
    e = bare(e);
    if (e->kind == EX_COLUMN) {
        if (e->depth || e->col < -1) return false;
        x->col = e->col == t->ipk ? ROWID : e->col;
        x->aff = x->col < 0 ? AFF_INTEGER : e->aff;
    } else {
        if (!exprs || e->kind == EX_ROW || narrow_fixed(e)) return false;
        x->col = EXPRESSION;
        x->aff = expr_affinity_of(e);
    }
    x->e = e;
    return true;
}

static bool numeric(int aff) { return aff == AFF_NUMERIC || aff == AFF_INTEGER || aff == AFF_REAL; }

static bool sides(Arena *a, const Expr *w, const Table *t, bool exprs, Term *x);

enum { SAME = 32 };

/* The values e, one side of an OR, compares x's side with, into v[*n]…:
 * x = 1, or x IN (1, 2); false: something else (first: any x will do). */
static bool same_side(Arena *a, const Expr *e, const Table *t, bool exprs, bool first, Term *x, Expr **v, int *n) {
    if (e->kind == EX_BINARY && e->op == OP_OR) {
        return same_side(a, e->a, t, exprs, first, x, v, n) && same_side(a, e->b, t, exprs, false, x, v, n);
    }
    Term y;
    if (e->kind == EX_BINARY && e->op != OP_EQ) return false;
    memset(&y, 0, sizeof y);
    if ((e->kind != EX_BINARY && e->kind != EX_IN) || e->sub || e->rown || !sides(a, e, t, exprs, &y) || y.converts) return false;
    y.w = x->w;
    y.coll = e->coll;
    if (first) *x = y;
    else if (y.col != x->col || e->coll != x->coll || y.aff != x->aff || (y.col == EXPRESSION && !xpath_same(y.e, x->e, 0))) return false;
    const int m = e->kind == EX_IN ? e->nargs : 1;
    for (int i = 0; i < m; i++) {
        Expr *k = e->kind == EX_IN ? e->args[i] : (Expr *)y.eq;
        if (*n == SAME || !k->konst || expr_affinity_of(k) != -1) return false;
        v[(*n)++] = k;
    }
    return true;
}

/* x = 1 OR x = 2 as x IN (1, 2), as SQLite reads it. */
static bool or_as_in(Arena *a, const Expr *w, const Table *t, bool exprs, Term *x) {
    Expr *v[SAME];
    int n = 0;
    if (!same_side(a, w, t, exprs, true, x, v, &n)) return false;
    Expr *in = arena_alloc(a, sizeof *in);
    in->kind = EX_IN;
    in->off = w->off;
    in->a = (Expr *)x->e;
    in->coll = x->coll;
    in->nargs = n;
    in->args = arena_alloc(a, sizeof *in->args * (size_t)n);
    memcpy(in->args, v, sizeof *v * (size_t)n);
    x->how = T_IN;
    x->eq = NULL;
    x->in = in;
    return true;
}

static bool sides(Arena *a, const Expr *w, const Table *t, bool exprs, Term *x) {
    if (w->kind == EX_BETWEEN) {
        if (w->negated || w->coll_lo != w->coll_hi || !ix_own_side(w->a, t, exprs, x) || !narrow_fixed(w->b) || !narrow_fixed(w->c)) return false;
        x->how = T_RANGE;
        x->lo = w->b;
        x->hi = w->c;
        x->converts = narrow_converts(w->b, x->aff) | narrow_converts(w->c, x->aff);
    } else if (w->kind == EX_IN) {
        if (w->negated || (!w->sub && w->nargs < 1) || !ix_own_side(w->a, t, exprs, x)) return false;
        for (int i = 0; i < w->nargs; i++) {
            if (!w->args[i]->konst) return false;
        }
        x->how = T_IN;
        x->in = w;
    } else if (w->kind == EX_BINARY && w->op == OP_OR) {
        return or_as_in(a, w, t, exprs, x);
    } else if (w->kind == EX_LIKE) {
        if (w->negated || !ix_own_side(w->a, t, exprs, x) || x->col == ROWID || numeric(x->aff) || !narrow_fixed(w->b) || (w->c && !w->c->konst)) return false;
        x->how = T_RANGE;
        x->like = true;
        x->coll = w->glob ? COLL_BINARY : COLL_NOCASE;
        x->lo = x->hi = w->b;
    } else if (w->kind == EX_BINARY && (w->op == OP_EQ || w->op == OP_IS || (w->op >= OP_LT && w->op <= OP_GE))) {
        const bool first = ix_own_side(w->a, t, exprs, x) && narrow_fixed(w->b);
        if (!first && !(ix_own_side(w->b, t, exprs, x) && narrow_fixed(w->a))) return false;
        const Expr *k = first ? w->b : w->a;
        x->converts = narrow_converts(k, x->aff);
        if (w->op == OP_EQ || w->op == OP_IS) {
            x->how = T_EQ;
            x->eq = k;
        } else {
            x->how = T_RANGE;
            const bool strict = w->op == OP_LT || w->op == OP_GT;
            if ((w->op == OP_LT || w->op == OP_LE) == first) x->hi = k, x->hi_strict = strict;
            else x->lo = k, x->lo_strict = strict;
        }
    } else {
        return false;
    }
    return true;
}

void ix_terms_of(Arena *a, const Expr *const *w, int n, const Table *t, bool exprs, Terms *ts) {
    ts->n = n;
    ts->all = false;
    ts->arena = a;
    for (int i = 0; i < n; i++) {
        Term *x = &ts->t[i];
        memset(x, 0, sizeof *x);
        x->w = w[i];
        x->coll = w[i]->coll;
        if (!sides(a, w[i], t, exprs, x)) x->e = NULL;
    }
}

void ix_terms(Arena *a, const Expr *where, const Table *t, bool exprs, Terms *ts) {
    const Expr *w[AND_TERMS];
    const int n = narrow_terms(where, w, 0);
    ix_terms_of(a, w, n, t, exprs, ts);
    ts->all = n < AND_TERMS;
}

/* The bounds on x's column that the sides of the OR w have; false: one has
 * none. */
static bool or_arms(Arena *a, const Expr *w, const Table *t, Term *x, int *n) {
    if (w->kind == EX_BINARY && w->op == OP_OR) return or_arms(a, w->a, t, x, n) && or_arms(a, w->b, t, x, n);
    if (*n == OR_ARMS) return false;
    const Expr *part[AND_TERMS];
    const int m = narrow_terms(w, part, 0);
    bool lo = false, hi = false;
    for (int i = 0; i < m; i++) {
        Term y;
        memset(&y, 0, sizeof y);
        if (part[i]->kind != EX_BINARY || !sides(a, part[i], t, false, &y) || y.col != x->col || y.how == T_IN || y.converts || part[i]->coll) continue;
        const Expr *l = y.how == T_EQ ? y.eq : y.lo, *h = y.how == T_EQ ? y.eq : y.hi;
        if (l && !lo) x->orlo[x->norlo] = l, x->orlos[x->norlo++] = y.lo_strict, lo = true;
        if (h && !hi) x->orhi[x->norhi] = h, x->orhis[x->norhi++] = y.hi_strict, hi = true;
        x->e = y.e;
        x->aff = y.aff;
    }
    ++*n;
    return lo || hi;
}

void ix_or_bounds(Arena *a, const Table *t, int col, Terms *ts) {
    for (int i = 0; i < ts->n; i++) {
        Term *x = &ts->t[i];
        if (x->e || x->w->kind != EX_BINARY || x->w->op != OP_OR) continue;
        int n = 0;
        Term y = {.w = x->w, .col = col, .how = T_RANGE};
        if (!or_arms(a, x->w, t, &y, &n)) continue;
        if (y.norlo < n) y.norlo = 0;
        if (y.norhi < n) y.norhi = 0;
        if (!y.norlo && !y.norhi) continue;
        y.lo = y.norlo ? y.orlo[0] : NULL;
        y.hi = y.norhi ? y.orhi[0] : NULL;
        *x = y;
    }
}

static int cmp_value(const void *a, const void *b) { return value_compare(*(const Value *)a, *(const Value *)b); }

/* The texts a LIKE or GLOB lets through start with what its pattern starts
 * with up to the first wildcard: they lie from that (x->lov) up to the next
 * text that does not (x->hiv). */
static bool pattern_bounds(EvalCtx *ctx, Term *x) {
    Value p, esc = v_null();
    DbError *saved = ctx->err, scratch = {0};
    ctx->err = &scratch;
    const bool ok = eval_expr(ctx, x->lo, &p) && (!x->w->c || eval_expr(ctx, x->w->c, &esc));
    ctx->err = saved;
    if (!ok || p.type != VT_TEXT || (x->w->c && (esc.type != VT_TEXT || !esc.n))) return false;
    char *s = arena_alloc_raw(ctx->arena, (size_t)p.n + 1);
    uint32_t n = 0, i = 0;
    while (i < p.n) {
        if (esc.type == VT_TEXT && p.n - i > esc.n && memcmp(p.u.s + i, esc.u.s, esc.n) == 0) {
            i += esc.n;
        } else if (x->w->glob ? p.u.s[i] == '*' || p.u.s[i] == '?' || p.u.s[i] == '[' : p.u.s[i] == '%' || p.u.s[i] == '_') {
            break;
        }
        s[n++] = p.u.s[i++];
    }
    x->exact = i + 1 == p.n && p.u.s[i] == (x->w->glob ? '*' : '%'); /* (only that start is asked for) */
    x->lov = value_coll_key(ctx->arena, v_text(s, n), x->coll);
    char *end = arena_strndup(ctx->arena, x->lov.u.s, n);
    while (n && (unsigned char)end[n - 1] == 0xFF) n--;
    if (!n) return false;
    end[n - 1] = (char)((unsigned char)end[n - 1] + 1);
    x->hiv = v_text(end, n);
    x->hi_strict = true;
    return true;
}

/* The bound that all sides of an OR keep: the greatest of e[0 … n), or the
 * smallest. */
static bool widest(EvalCtx *ctx, const Term *x, const Expr *const *e, const bool *strict, int n, bool greatest, Value *v, bool *is_strict) {
    for (int i = 0; i < n; i++) {
        Value y;
        if (!narrow_converted(ctx, e[i], x->aff, &y) || y.type == VT_NULL) return false;
        const int c = i ? value_compare(y, *v) : 0;
        if (!i || (greatest ? c > 0 : c < 0)) *v = y, *is_strict = strict[i];
        else if (c == 0) *is_strict = *is_strict && strict[i];
    }
    return true;
}

/* The values of x's other side; false: it cannot be used after all. */
static bool make_values(EvalCtx *ctx, const Table *t, Term *x) {
    if (x->ready) return x->e;
    x->ready = true;
    bool ok = true;
    if (x->how == T_EQ) {
        ok = narrow_converted(ctx, x->eq, x->aff, &x->v);
        if (ok) x->v = value_coll_key(ctx->arena, x->v, x->coll);
        x->none = x->v.type == VT_NULL && x->w->op == OP_EQ;
        x->exact = true;
    } else if (x->how == T_IN) {
        ok = !(x->in->sub && in_wants_index(ctx, x->in, t->rows.len)) && narrow_in_list(ctx, x->in, x->aff, narrow_lookups_max(t), &x->list, &x->nlist);
        if (ok) {
            for (int i = 0; i < x->nlist && x->coll; i++) x->list[i] = value_coll_key(ctx->arena, x->list[i], x->coll);
            qsort(x->list, (size_t)x->nlist, sizeof *x->list, cmp_value);
            int n = 0;
            for (int i = 0; i < x->nlist; i++) {
                if (!n || value_compare(x->list[i], x->list[n - 1]) != 0) x->list[n++] = x->list[i];
            }
            x->nlist = n;
            x->exact = true;
        }
    } else if (x->like) {
        ok = pattern_bounds(ctx, x);
    } else if (x->norlo || x->norhi) { /* (its sides say more: never exact) */
        ok = widest(ctx, x, x->orlo, x->orlos, x->norlo, false, &x->lov, &x->lo_strict) &&
             widest(ctx, x, x->orhi, x->orhis, x->norhi, true, &x->hiv, &x->hi_strict);
    } else {
        ok = (!x->lo || narrow_converted(ctx, x->lo, x->aff, &x->lov)) && (!x->hi || narrow_converted(ctx, x->hi, x->aff, &x->hiv));
        if (!ok) x->lov = x->hiv = v_null();
        x->lov = value_coll_key(ctx->arena, x->lov, x->coll);
        x->hiv = value_coll_key(ctx->arena, x->hiv, x->coll);
        x->none = (x->lo && x->lov.type == VT_NULL) || (x->hi && x->hiv.type == VT_NULL);
        x->exact = narrow_plain_bound(x->lo ? &x->lov : NULL, x->aff) && narrow_plain_bound(x->hi ? &x->hiv : NULL, x->aff);
    }
    if (!ok) x->e = NULL;
    return ok;
}

int ix_log(uint64_t n) { return n < 2 ? 0 : 10 * (63 - __builtin_clzll(n)); }

/* Rows left of `rows` by bounds: a quarter for each side, less for both. */
int ix_bounded(int rows, bool both) {
    const int less = rows - (both ? 60 : 20), least = rows - (both ? 2 : 1), r = less < 10 ? 10 : less;
    return r < least ? r : least;
}

/* Is e, a side of a condition or an ORDER BY term, col its column, item j
 * of ix, both under collation coll? */
bool ix_is_item(const Table *t, const Expr *e, int col, int coll, const Index *ix, int j) {
    if ((!ix->xp && !ix->k) || j == ix->n) return col == ROWID && !coll;
    if (!ix->xp) return col >= 0 && col == ix->k->cols[j] && !coll && !key_coll(t, ix->k, j);
    const Expr *item = ix->xp->e[j];
    if (coll != ix->xp->coll[j]) return false;
    return item->kind == EX_COLUMN ? col >= 0 && col == item->col : col == EXPRESSION && xpath_same(e, item, 0);
}

/* The term number that fixes item j, else one with a list (*list), else -1. */
int ix_fixes(const Table *t, const Terms *ts, const Index *ix, int j, bool *list) {
    int in = -1;
    for (int i = 0; i < ts->n; i++) {
        const Term *x = &ts->t[i];
        if (!x->e || x->how == T_RANGE || (x->converts && !ix->xp) || !ix_is_item(t, x->e, x->col, x->coll, ix, j)) continue;
        if (x->how == T_EQ) {
            *list = false;
            return i;
        }
        if (in < 0) in = i;
    }
    *list = true;
    return in;
}

/* The bounds on item j: a set of terms; *both: a lower and an upper one. */
uint32_t ix_bounds(const Table *t, const Terms *ts, const Index *ix, int j, bool *both) {
    uint32_t set = 0;
    bool lo = false, hi = false;
    for (int i = 0; i < ts->n; i++) {
        const Term *x = &ts->t[i];
        if (!x->e || x->how != T_RANGE || (x->converts && !ix->xp) || !ix_is_item(t, x->e, x->col, x->coll, ix, j)) continue;
        set |= 1u << i;
        lo = lo || x->lo;
        hi = hi || x->hi;
    }
    *both = lo && hi;
    return set;
}

/* Is e NULL in every row where x is? */
static bool null_with(const Expr *e, const Expr *x) {
    if (!e || e->rown) return false;
    if (xpath_same(e, x, 0)) return true;
    switch (e->kind) {
    case EX_BINARY:
        if (e->op == OP_AND || e->op == OP_OR || e->op == OP_IS || e->op == OP_ISNOT || e->op == OP_PTR || e->op == OP_PTR2) return false;
        return null_with(e->a, x) || null_with(e->b, x);
    case EX_UNARY: return e->op != OP_PLAIN && null_with(e->a, x);
    case EX_COLLATE: return null_with(e->a, x);
    case EX_IN: return !e->sub && e->nargs && null_with(e->a, x);
    default: return false;
    }
}

/* Is w `x LIKE 'k%'`, a pattern that starts with characters of its own, which
 * do not look like a number if x is no column of texts? (SQLite adds bounds
 * of x to it then.) */
static bool like_prefix(Arena *a, const Expr *w, const Expr *x) {
    if (w->kind != EX_LIKE || w->negated || w->b->kind != EX_LITERAL || w->b->lit.type != VT_TEXT || (w->c && w->c->kind != EX_LITERAL) || !xpath_same(w->a, x, 0)) return false;
    const Value p = w->b->lit;
    const char *any = w->glob ? "*?[" : "%_";
    const int esc = w->c && w->c->lit.type == VT_TEXT && w->c->lit.n ? w->c->lit.u.s[0] : -1;
    char *s = arena_alloc_raw(a, (size_t)p.n + 1);
    uint32_t n = 0;
    for (uint32_t i = 0; i < p.n && !(p.u.s[i] && strchr(any, p.u.s[i])); i++) {
        if (p.u.s[i] == esc && i + 1 < p.n) i++;
        s[n++] = p.u.s[i];
    }
    if (!n) return false;
    if (w->a->kind == EX_COLUMN && w->a->aff == AFF_TEXT) return true;
    const bool number = apply_affinity(a, v_text(s, n), AFF_NUMERIC).type != VT_TEXT || (n == 1 && s[0] == '-');
    s[n - 1]++;
    return !number && apply_affinity(a, v_text(s, n), AFF_NUMERIC).type == VT_TEXT;
}

/* Is w, a term of WHERE, true in no row where x is NULL? */
bool ix_needs(Arena *a, const Expr *w, const Expr *x) {
    if (like_prefix(a, w, x)) return true;
    if (w->kind == EX_BETWEEN && !w->negated && !w->rown) return null_with(w->a, x) || null_with(w->b, x) || null_with(w->c, x);
    if (w->kind == EX_IN && w->sub && !w->negated && !w->rown) return null_with(w->a, x);
    if (w->kind == EX_BINARY && w->op == OP_IS && w->b->truefalse) return null_with(w->a->a, x); /* (x IS TRUE is (x AND 1) IS 1) */
    return null_with(w, x);
}

/* Does WHERE, with the terms ts, imply p (a partial index's condition, as
 * SQLite sees it)? The terms that are parts of p go into *holds. */
static bool implied(Arena *a, const Terms *ts, const Expr *p, uint32_t *holds) {
    if (p->kind == EX_BINARY && p->op == OP_AND) return implied(a, ts, p->a, holds) && implied(a, ts, p->b, holds);
    for (int i = 0; i < ts->n; i++) {
        const Expr *w = ts->t[i].w;
        const bool turned = w->kind == EX_BINARY && p->kind == EX_BINARY && w->op == p->op && (w->op == OP_EQ || w->op == OP_IS) && w->coll == p->coll &&
                            xpath_same(w->a, p->b, 0) && xpath_same(w->b, p->a, 0);
        if (!turned && !xpath_same(w, p, 0)) continue;
        *holds |= 1u << i;
        return true;
    }
    if (p->kind == EX_BINARY && p->op == OP_OR) {
        uint32_t part = 0; /* (a term that is one side of it says no more than that) */
        return implied(a, ts, p->a, &part) || implied(a, ts, p->b, &part);
    }
    if (p->kind == EX_BINARY && p->op == OP_ISNOT && p->b->kind == EX_LITERAL && p->b->lit.type == VT_NULL) {
        for (int i = 0; i < ts->n; i++) { /* (x = 5 is not true for a NULL) */
            const Term *x = &ts->t[i];
            if (x->e && !x->like && !(x->how == T_EQ && x->w->op == OP_IS) && xpath_same(x->e, bare(p->a), 0)) return true;
            if (ix_needs(a, x->w, bare(p->a))) return true;
        }
    }
    return false;
}

bool ix_holds(Arena *a, const Expr *where, const Table *t, const Expr *condition) {
    Terms ts;
    uint32_t holds = 0;
    ix_terms(a, where, t, true, &ts);
    return implied(a, &ts, condition, &holds);
}

bool ix_has_item(const EvalCtx *ctx, Table *t, const Expr *e) {
    int n = 0;
    const XPath *x = t->xindexes.len && e->kind != EX_COLUMN && !e->konst ? xpaths_of((Db *)ctx->db, t, &n) : NULL;
    for (int i = 0; i < n; i++) {
        for (int j = 0; j < x[i].n; j++) {
            if (xpath_same(e, x[i].e[j], 0)) return true;
        }
    }
    return false;
}

/* What the conditions do for index ix. */
Pick ix_pick(const Table *t, const Terms *ts, Index ix) {
    static const unsigned char fan[5] = {33, 32, 30, 28, 27}; /* rows of one key: 10, 9, 8, 7, 6 */
    Pick p = {.ix = ix, .in = -1};
    int lists = 0;
    if (ix.xp && ix.xp->where && !implied(ts->arena, ts, ix.xp->where, &p.holds)) {
        p.holds = 0;
        return p;
    }
    for (int j = 0; j <= ix.n && j < AND_TERMS - 1; j++) { /* (after the last one: the rowid) */
        bool list = false, both;
        const int i = j < ix.n ? ix_fixes(t, ts, &ix, j, &list) : -1;
        if (i >= 0 && !(list && p.in >= 0)) {
            if (list) p.in = j, lists = ts->t[i].in->sub ? 46 : ix_log((uint64_t)ts->t[i].in->nargs);
            p.at[p.n++] = (unsigned char)i;
            p.on_items |= 1u << i;
            continue;
        }
        const uint32_t b = ix_bounds(t, ts, &ix, j, &both);
        p.on_items |= b;
        p.range = b != 0;
        p.est = b ? ix_bounded(p.n ? fan[p.n < 5 ? p.n - 1 : 4] : ALL, both) + lists : 0;
        break;
    }
    if (!p.range) p.est = ix.unique && p.n == ix.n ? lists : (p.n ? fan[p.n < 5 ? p.n - 1 : 4] : ALL) + lists;
    if (ix.xp && ix.xp->where && !p.on_items) p.whole = true, p.est -= 10;
    p.used = p.on_items | p.holds;
    return p;
}

/* The tightest of the bounds in set (false: nothing lies between them). */
bool ix_tighten(const Terms *ts, uint32_t set, KeyProbe *q) {
    for (int i = 0; i < ts->n; i++) {
        const Term *x = &ts->t[i];
        if (!(set >> i & 1) || x->how != T_RANGE) continue;
        if (x->none) return false;
        const int lo = !x->lo ? -1 : !q->lo ? 1 : value_compare(x->lov, *q->lo);
        if (lo > 0 || (lo == 0 && x->lo_strict)) q->lo = &x->lov, q->lo_strict = x->lo_strict;
        const int hi = !x->hi ? 1 : !q->hi ? -1 : value_compare(x->hiv, *q->hi);
        if (hi < 0 || (hi == 0 && x->hi_strict)) q->hi = &x->hiv, q->hi_strict = x->hi_strict;
    }
    return true;
}

/* The rows of a list of rowids, or between bounds. */
static bool find_rowids(Scan *sc, Table *t, const Terms *ts, const Pick *p, Found *f) {
    if (p->in < 0) {
        KeyProbe q = {0};
        size_t to;
        *f = (Found){0};
        if (p->n) {
            const Term *x = &ts->t[p->at[0]];
            if (x->none || x->v.type == VT_NULL) return true;
            q.lo = q.hi = &x->v;
        } else if (!ix_tighten(ts, p->on_items, &q)) {
            return true;
        }
        if (!colidx_rowid_span(t, q.lo, q.lo_strict, q.hi, q.hi_strict, &f->from, &to)) return false;
        f->n = to - f->from;
        return true;
    }
    int64_t *id;
    int n;
    if (!colidx_rowid_ordered(t) || (ts->t[p->at[0]].in->sub && in_wants_index(sc->ctx, ts->t[p->at[0]].in, t->rows.len)) || !narrow_rowids(sc->ctx, ts->t[p->at[0]].in, narrow_lookups_max(t), &id, &n)) return false;
    uint32_t *pos = arena_alloc_raw(sc->ctx->arena, ((size_t)n + 1) * sizeof *pos);
    size_t m = 0;
    for (int i = 0; i < n; i++) {
        size_t lo = 0, hi = t->rows.len;
        while (lo < hi) {
            const size_t mid = (lo + hi) / 2;
            if (t->rows.items[mid]->rowid < id[i]) lo = mid + 1;
            else hi = mid;
        }
        if (lo < t->rows.len && t->rows.items[lo]->rowid == id[i]) pos[m++] = (uint32_t)lo;
    }
    *f = (Found){.pos = pos, .n = m};
    return true;
}

/* Are there no numbers and no blobs on the column of k (v's index) that q
 * bounds, in rows with its other values? (LIKE sees them as texts, their
 * place in the index is another.) */
static bool only_texts(Table *v, const TableKey *k, const KeyProbe *q, Arena *a) {
    const Value low = v_real(-INFINITY), high = v_real(INFINITY), blob = v_blob("", 0);
    const uint32_t *pos;
    size_t n;
    KeyProbe other = {.eq = q->eq, .neq = q->neq, .lo = &low, .hi = &high};
    if (!colidx_find(v, k, &other, a, &pos, &n) || n) return false;
    other.lo = &blob;
    other.hi = NULL;
    return colidx_find(v, k, &other, a, &pos, &n) && !n;
}

/* The rows p finds; false if it cannot now. */
bool ix_find(Scan *sc, Table *t, Terms *ts, const Pick *p, Found *f) {
    EvalCtx *ctx = sc->ctx;
    if (!p->ix.k && !p->ix.xp) {
        if (p->in < 0) {
            for (int i = 0; i < ts->n; i++) {
                if ((p->on_items >> i & 1) && !make_values(ctx, t, &ts->t[i])) return false;
            }
        }
        if (!find_rowids(sc, t, ts, p, f)) return false;
        if (p->in >= 0) ts->t[p->at[0]].exact = true;
        return true;
    }
    static const uint32_t none = 0;
    *f = (Found){.pos = &none};
    for (int i = 0; i < ts->n; i++) {
        if ((p->on_items >> i & 1) && !make_values(ctx, t, &ts->t[i])) return false;
    }
    const XPath *xp = p->ix.xp;
    Table *v = xp ? xvals_table(ctx->db, t, xp) : t; /* (positions there are positions in t) */
    if (!v) return false;
    const TableKey *k = xp ? &v->indexes.items[0] : p->ix.k;
    for (int i = 0; i < ts->n && xp; i++) {
        const Term *x = &ts->t[i];
        if (!(p->on_items >> i & 1) || !x->converts) continue;
        int j = 0;
        while (j < p->n && p->at[j] != i) j++;
        if (xvals_have(t, xp, j, x->converts)) return false;
    }
    Value vals[AND_TERMS + 1], *eq = vals;
    KeyProbe q = {.eq = vals, .neq = p->n};
    if (xp && xp->where) vals[0] = v_int(1), eq++, q.neq++;
    for (int j = 0; j < p->n; j++) { /* (none of its rows if one is never true) */
        const Term *x = &ts->t[p->at[j]];
        if (x->none) return true;
        if (j != p->in) eq[j] = x->v;
    }
    if (!ix_tighten(ts, p->on_items, &q)) return true;
    for (int i = 0; i < ts->n; i++) {
        if ((p->on_items >> i & 1) && ts->t[i].like && (p->in >= 0 || !only_texts(v, k, &q, ctx->arena))) return false;
    }
    if (p->in < 0) return colidx_find(v, k, &q, ctx->arena, &f->pos, &f->n);
    const Term *x = &ts->t[p->at[p->in]];
    uint32_t *pos = NULL;
    size_t cap = 0;
    for (int i = 0; i < x->nlist; i++) {
        const uint32_t *run;
        size_t m;
        eq[p->in] = x->list[i];
        if (!colidx_find(v, k, &q, ctx->arena, &run, &m)) return false;
        if (f->n + m > cap) {
            const size_t c = (f->n + m) * 2 + 16;
            pos = arena_realloc(ctx->arena, pos, cap * sizeof *pos, c * sizeof *pos);
            cap = c;
        }
        if (m) memcpy(pos + f->n, run, m * sizeof *pos); /* pos is NULL until a key matches */
        f->n += m;
    }
    if (pos) f->pos = pos;
    return true;
}

/* A range of prefixes (colindex.h colidx_prefix), both ends included, and
 * the values they come from. */
typedef struct KeyRange {
    uint64_t lo, hi;
    const Value *vlo, *vhi;
    bool lo_strict, hi_strict;
} KeyRange;

static KeyRange only(const Value *v) {
    const uint64_t p = colidx_prefix(*v);
    return (KeyRange){.lo = p, .hi = p, .vlo = v, .vhi = v};
}

/* The prefixes item j of p's index has in the rows it finds, as ranges in
 * out: how many (-1: any). */
static int item_ranges(const Terms *ts, const Pick *p, int j, KeyRange *out) {
    enum { CLASS = 61 };
    int n = 0, extra = 0;
    if (j < p->n) {
        const Term *x = &ts->t[p->at[j]];
        extra = x->converts;
        if (x->how == T_IN) {
            for (int i = 0; i < x->nlist; i++) out[n++] = only(&x->list[i]);
        } else {
            out[n++] = only(&x->v);
        }
    } else if (j == p->n && p->range && j < p->ix.n) {
        KeyProbe q = {0};
        if (!ix_tighten(ts, p->on_items, &q)) return 0;
        for (int i = 0; i < ts->n; i++) {
            const Term *x = &ts->t[i];
            if (!(p->on_items >> i & 1) || x->how != T_RANGE) continue;
            extra |= x->converts | (x->like ? XV_NUMBERS : 0);
            if (x->like) out[n++] = (KeyRange){.lo = (uint64_t)3 << CLASS, .hi = ((uint64_t)4 << CLASS) - 1}; /* (blobs, too) */
        }
        out[n++] = (KeyRange){q.lo ? colidx_prefix(*q.lo) : 1, q.hi ? colidx_prefix(*q.hi) : UINT64_MAX, q.lo, q.hi, q.lo_strict, q.hi_strict};
    } else {
        return -1;
    }
    /* (values that the comparison converts lie elsewhere) */
    if (extra & XV_NUMBERS) out[n++] = (KeyRange){.lo = (uint64_t)1 << CLASS, .hi = ((uint64_t)2 << CLASS) - 1};
    if (extra & XV_TEXTS) out[n++] = (KeyRange){.lo = (uint64_t)2 << CLASS, .hi = ((uint64_t)3 << CLASS) - 1};
    return n;
}

static int cmp_prefix(uint64_t a, uint64_t b) { return (a > b) - (a < b); }

static int cmp_bound(const Value *a, const Value *b) {
    if (!a || !b) return (a != NULL) - (b != NULL);
    return a == b ? 0 : value_compare(*a, *b);
}

static int cmp_pair(const void *a, const void *b) {
    const KeyPair *x = a, *y = b;
    int c = cmp_prefix(x->lo0, y->lo0);
    if (!c) c = cmp_bound(x->lo[0], y->lo[0]);
    if (!c) c = cmp_prefix(x->lo1, y->lo1);
    if (!c) c = cmp_bound(x->lo[1], y->lo[1]);
    if (!c) c = cmp_prefix(x->hi0, y->hi0);
    return c ? c : cmp_prefix(x->hi1, y->hi1);
}

int ix_pairs_sort(KeyPair *k, int n) {
    if (n > 1) qsort(k, (size_t)n, sizeof *k, cmp_pair);
    int o = 0;
    for (int i = 0; i < n; i++) {
        if (!o || cmp_pair(&k[i], &k[o - 1]) != 0) k[o++] = k[i];
    }
    return o;
}

static KeyPair pair_of(const KeyRange *a, const KeyRange *b) {
    return (KeyPair){a->lo, a->hi, b->lo, b->hi, {a->vlo, b->vlo}, {a->vhi, b->vhi}, a->lo_strict || b->lo_strict, a->hi_strict || b->hi_strict};
}

static const KeyRange ANY = {.lo = 0, .hi = UINT64_MAX};

KeyPair ix_pair(const Value *a, const Value *b) {
    const KeyRange x = only(a), y = b ? only(b) : ANY;
    return pair_of(&x, &y);
}

bool ix_pairs(Scan *sc, Table *t, Terms *ts, const Pick *p, KeyPair **out, int *n) {
    enum { MOST = 4096 };
    Arena *a = sc->ctx->arena;
    size_t room = 8;
    *n = 0;
    *out = NULL;
    for (int i = 0; i < ts->n; i++) {
        Term *x = &ts->t[i];
        if (!(p->on_items >> i & 1)) continue;
        if (!make_values(sc->ctx, t, x)) return false;
        if (x->none) return true;
        if (x->how == T_IN) room += (size_t)x->nlist;
    }
    room += (size_t)ts->n;
    KeyRange *r0 = arena_alloc_raw(a, sizeof *r0 * room), *r1 = arena_alloc_raw(a, sizeof *r1 * room);
    int n0 = item_ranges(ts, p, 0, r0), n1 = item_ranges(ts, p, 1, r1);
    if (n0 < 0) r0[0] = ANY, n0 = 1; /* (a partial index read whole) */
    if (n1 < 0 || (uint64_t)n0 * (uint64_t)n1 > MOST) r1[0] = ANY, n1 = 1;
    KeyPair *k = arena_alloc_raw(a, sizeof *k * ((size_t)n0 * (size_t)n1 + 1));
    int m = 0;
    for (int i = 0; i < n0; i++) {
        for (int j = 0; j < n1; j++) k[m++] = pair_of(&r0[i], &r1[j]);
    }
    *out = k;
    *n = ix_pairs_sort(k, m);
    return true;
}

/* t's index number i (keys, others, automatic ones, those with values of
 * their own: nxp of them); false after the last. */
bool ix_at(const Table *t, const XPath *xp, int nxp, size_t i, Index *ix) {
    *ix = (Index){.unique = i < t->keys.len};
    if (i < t->keys.len) {
        ix->k = &t->keys.items[i];
    } else if ((i -= t->keys.len) < t->indexes.len) {
        ix->k = &t->indexes.items[i];
    } else {
        i -= t->indexes.len;
        const size_t autos = __atomic_load_n(&t->auto_keys.len, __ATOMIC_ACQUIRE);
        if (i < autos) {
            ix->k = &t->auto_keys.items[i];
            ix->automatic = true;
        } else if (i - autos < (size_t)nxp) {
            ix->xp = &xp[i - autos];
            ix->unique = ix->xp->unique;
            ix->n = ix->xp->n;
            return true;
        } else {
            return false;
        }
    }
    ix->n = ix->k->n;
    return true;
}

int ix_picks(const Table *t, const XPath *xp, int nxp, const Terms *ts, Pick *out) {
    int n = 0;
    Index ix;
    for (size_t i = 0; n < PICKS - 2 && ix_at(t, xp, nxp, i, &ix); i++) {
        const Pick p = ix_pick(t, ts, ix);
        if ((p.used || p.whole) && (p.n || !ix.automatic)) out[n++] = p; /* (bounds alone: no automatic index, as SQLite) */
    }
    bool list, both;
    ix = (Index){.n = 1};
    const int in = ix_fixes(t, ts, &ix, 0, &list);
    const uint32_t b = ix_bounds(t, ts, &ix, 0, &both);
    if (in >= 0 && !list) {
        out[n++] = (Pick){.ix = ix, .n = 1, .in = -1, .on_items = 1u << in, .used = 1u << in, .at = {(unsigned char)in}};
    } else if (in >= 0) {
        out[n++] = (Pick){.ix = ix, .n = 1, .in = 0, .on_items = 1u << in, .used = 1u << in, .at = {(unsigned char)in}, .est = ts->t[in].in->sub ? 46 : ix_log((uint64_t)ts->t[in].in->nargs)};
    } else if (b) {
        out[n++] = (Pick){.ix = ix, .in = -1, .range = true, .on_items = b, .used = b, .est = ix_bounded(ALL, both)};
    }
    return n;
}

static const char *item_name(const Table *t, const Index *ix, int j) {
    if (j == ix->n) return "rowid";
    const Expr *e = ix->xp ? ix->xp->e[j] : NULL;
    if (e) return e->kind == EX_COLUMN ? t->cols[e->col].name : "<expr>";
    return ix->k ? t->cols[ix->k->cols[j]].name : "rowid";
}

/* EXPLAIN QUERY PLAN's text of p's conditions, as SQLite writes them. */
const char *ix_conditions(const Table *t, const Terms *ts, const Pick *p, Arena *a) {
    StrBuf sb = {0};
    if (p->whole) return "";
    sb_puts(&sb, " (");
    for (int j = 0; j < p->n; j++) sb_printf(&sb, "%s%s=?", j ? " AND " : "", item_name(t, &p->ix, j));
    if (p->range) {
        const char *c = item_name(t, &p->ix, p->n);
        KeyProbe q = {0};
        ix_tighten(ts, p->on_items, &q);
        if (q.lo) sb_printf(&sb, "%s%s>?", p->n ? " AND " : "", c);
        if (q.hi) sb_printf(&sb, "%s%s<?", p->n || q.lo ? " AND " : "", c);
    }
    sb_puts(&sb, p->in >= 0 ? ") FOR IN-LIST" : ")");
    const char *s = arena_strndup(a, sb_cstr(&sb), sb.len);
    sb_free(&sb);
    return s;
}

void ix_name(const Table *t, const Index *ix, char *buf, size_t n) {
    if (ix->xp && !ix->xp->key) snprintf(buf, n, "INDEX %s", ix->xp->name);
    else if (ix->xp || ix->k) colidx_describe_key(t, ix->xp ? ix->xp->key : ix->k, buf, n);
    else snprintf(buf, n, "INTEGER PRIMARY KEY");
}
