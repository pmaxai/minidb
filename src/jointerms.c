/* What WHERE and ON can find rows by, for the planner of loops (joincost.c). */
#include "joincost_int.h"

/* The tables whose columns e names; with a subquery that is not bound yet
 * or reads too much to have it listed (Select.outer), all. */
static uint32_t reads(const SourceList *sl, const Expr *e) {
    if (!e || e->konst) return 0;
    if (e->kind == EX_COLUMN) {
        const int s = e->depth ? -1 : access_src_of_col(sl, e->col);
        return s < 0 ? 0 : 1u << s;
    }
    if (e->kind == EX_MATCH && e->a && e->b && e->b->konst) return reads(sl, e->a);
    if ((e->sub && (!e->sub->ran || e->sub->no_memo)) || e->win || e->kind == EX_MATCH || e->kind == EX_FTS_AUX) return UINT32_MAX;
    uint32_t r = reads(sl, e->a) | reads(sl, e->b) | reads(sl, e->c);
    for (int i = 0; e->sub && i < e->sub->nouter; i++) r |= reads(sl, e->sub->outer[i]);
    for (int i = 0; i < e->nargs; i++) r |= reads(sl, e->args[i]);
    return r;
}

uint32_t access_reads(const SourceList *sl, const Expr *e) { return reads(sl, e); }

/* The column of source s that e is (its number of columns: the rowid), or -1. */
int jc_column(const SourceList *sl, int s, const Expr *e) {
    const int c = access_level_col(sl, s, e);
    return c >= 0 && c == sl->src[s].t->ipk ? sl->src[s].t->ncols : c;
}

/* Are there subqueries in e other than e itself, one that gives a value? (A
 * lookup's key is evaluated for each round.) */
static bool has_sub(const Expr *e) {
    if (!e || (e->kind == EX_SUBQUERY && !e->rown)) return false;
    if (e->sub || (e->a && e->a->sub) || (e->b && e->b->sub) || has_sub(e->a) || has_sub(e->b) || has_sub(e->c)) return true;
    for (int i = 0; i < e->nargs; i++) {
        if (has_sub(e->args[i])) return true;
    }
    return false;
}

/* SQLite makes no automatic index on a column that an index starts with
 * already (though its collation may not fit). */
static bool leads(const Table *t, int c) {
    for (size_t k = 0; k < t->keys.len; k++) {
        if (t->keys.items[k].cols[0] == c) return true;
    }
    for (size_t k = 0; k < t->indexes.len; k++) {
        if (t->indexes.items[k].cols[0] == c) return true;
    }
    return false;
}

static const Expr *bare(const Expr *e) { /* (w has the collation) */
    while (e->kind == EX_COLLATE) e = e->a;
    return e;
}

/* e, a side of w, as the column looked up by the other side(s), which read need. */
static void add_handle(const Plan *p, Term *t, Handle *h, const Expr *e, int how, uint32_t need, bool conv) {
    const SourceList *sl = p->sc->sl;
    e = bare(e);
    if (e->kind != EX_COLUMN || e->depth) return;
    const int s = access_src_of_col(sl, e->col);
    if (s < 0 || (need >> s & 1) || (p->sc->fills[s] ? t->outer != s : t->outer)) return;
    const int c = jc_column(sl, s, e);
    const bool rowid = c == sl->src[s].t->ncols;
    *h = (Handle){.src = s, .col = c, .how = how, .need = need, .index = rowid || !conv, .coll = t->w->kind == EX_BETWEEN ? t->w->coll_lo : t->w->coll,
                   .autos = how == H_EQ && !rowid && !conv && !t->derived && !sl->src[s].t->of_step && !leads(sl->src[s].t, c)};
}

/* x IS NULL, x IS NOT NULL. */
bool jc_is_null(const Expr *w) {
    return w->kind == EX_BINARY && (w->op == OP_IS || w->op == OP_ISNOT) && w->b->kind == EX_LITERAL && w->b->lit.type == VT_NULL && !w->b->bound;
}

/* … of a column that cannot be: SQLite drops such a condition (or knows
 * that it holds for no row). Not of one that comes from outside a folded
 * subquery: there it was not known to be such a column. */
static bool never_null(const Plan *p, const Expr *w) {
    if (!jc_is_null(w) || w->a->kind != EX_COLUMN || w->a->depth || w->a->as) return false;
    const int s = access_src_of_col(p->sc->sl, w->a->col);
    if (s < 0 || (p->sc->fills && p->sc->fills[s])) return false;
    const Table *t = p->sc->sl->src[s].t;
    const int c = jc_column(p->sc->sl, s, w->a);
    return c == t->ncols || (c >= 0 && t->cols[c].not_null);
}

static bool other_affinity(const Expr *col, const Expr *value) {
    const int aff = access_expr_aff(value);
    return aff >= 0 && aff != access_expr_aff(col);
}

/* Is w a LIKE or GLOB that finds texts between two in an index with its own
 * collation: a pattern whose start stands for itself, and could not be a
 * number (a column of texts has none)? */
static bool starts_alike(const Expr *w) {
    if (w->kind != EX_LIKE || w->negated || w->c || w->b->kind != EX_LITERAL || w->b->lit.type != VT_TEXT || !w->b->lit.n) return false;
    const char c = w->b->lit.u.s[0];
    if (w->glob ? c == '*' || c == '?' || c == '[' : c == '%' || c == '_') return false;
    return access_expr_aff(bare(w->a)) == AFF_TEXT || !((c >= '0' && c <= '9') || c == '-' || c == '+' || c == '.');
}

static void find_handles(const Plan *p, Term *t) {
    const SourceList *sl = p->sc->sl;
    const Expr *w = t->w;
    const bool eq = access_is_equal(w);
    if (eq || (w->kind == EX_BINARY && w->op >= OP_LT && w->op <= OP_GE)) {
        if (has_sub(w->a) || has_sub(w->b)) return;
        const uint32_t ra = reads(sl, w->a), rb = reads(sl, w->b);
        const bool less = w->op == OP_LT || w->op == OP_LE;
        add_handle(p, t, &t->h[0], w->a, eq ? H_EQ : less ? H_BELOW : H_ABOVE, rb, bare(w->a)->kind == EX_COLUMN && access_conv_col(bare(w->a)->aff, w->b));
        add_handle(p, t, &t->h[1], w->b, eq ? H_EQ : less ? H_ABOVE : H_BELOW, ra, bare(w->b)->kind == EX_COLUMN && access_conv_col(bare(w->b)->aff, w->a));
        t->h[0].other = other_affinity(w->a, w->b);
        t->h[1].other = other_affinity(w->b, w->a);
        t->h[0].is = t->h[1].is = eq && w->op == OP_IS;
    } else if (w->kind == EX_BINARY && (jc_is_null(w) || (w->op == OP_IS && w->b->konst && !w->b->truefalse && !has_sub(w->b)))) {
        const bool null = jc_is_null(w);
        add_handle(p, t, &t->h[0], w->a, w->op == OP_IS ? H_EQ : H_ABOVE, 0, !null && w->a->kind == EX_COLUMN && access_conv_col(w->a->aff, w->b));
        t->h[0].null = null;
        t->h[0].is = !null;
        t->h[0].other = !null && other_affinity(w->a, w->b);
        t->h[0].autos &= !null;
        if (null && w->a->kind == EX_COLUMN) t->h[0].coll = expr_collation(w->a), t->h[0].index = true;
    } else if (w->kind == EX_BETWEEN && !w->negated && !w->rown && w->coll_lo == w->coll_hi && !has_sub(w)) {
        add_handle(p, t, &t->h[0], w->a, H_BETWEEN, reads(sl, w->b) | reads(sl, w->c), false);
    } else if (starts_alike(w)) {
        add_handle(p, t, &t->h[0], w->a, H_BETWEEN, 0, false);
        t->h[0].coll = w->glob ? COLL_BINARY : COLL_NOCASE;
    } else if (w->kind == EX_IN && !w->negated && !w->rown && !(w->sub && w->sub->correlated)) {
        for (int i = 0; i < w->nargs; i++) {
            if (!w->args[i]->konst) return;
        }
        add_handle(p, t, &t->h[0], w->a, H_IN, 0, false);
        t->h[0].many = w->sub ? 46 : jc_l((uint64_t)w->nargs);
    }
}

/* L: how much a condition that no loop uses is thought to lower the number
 * of rows: a little, for each byte of a LIKE or GLOB pattern that stands
 * for itself (a [class] counts as one) to three quarters. */
static int lowers(const Expr *w) {
    if (w->kind != EX_LIKE || w->negated || w->b->kind != EX_LITERAL || w->b->lit.type != VT_TEXT) return 1;
    const char *s = w->b->lit.u.s;
    const uint32_t n = w->b->lit.n;
    int by = 1;
    for (uint32_t i = 0; i < n; i++) {
        if (w->glob ? s[i] == '*' || s[i] == '?' : s[i] == '%' || s[i] == '_') continue;
        if (w->glob && s[i] == '[') {
            while (i + 1 < n && s[i] != ']') i++;
        }
        by += 2;
    }
    return by;
}

void jc_add_terms(Plan *p, const Expr *w, int outer, bool derived) {
    if (!w) return;
    if (w->kind == EX_BINARY && w->op == OP_AND) {
        jc_add_terms(p, w->a, outer, derived);
        jc_add_terms(p, w->b, outer, derived);
        return;
    }
    if (p->nt == TERMS || w->konst || w->factored || never_null(p, w)) return; /* (SQLite does not see what the sides of an OR have in common) */
    Term *t = &p->t[p->nt++];
    *t = (Term){.w = w, .reads = reads(p->sc->sl, w) | (outer ? 1u << outer : 0), .outer = outer, .derived = derived, .lowers = p->own ? 1 : lowers(w)};
    if (w->kind == EX_BINARY && (w->op == OP_EQ || (w->op == OP_IS && !jc_is_null(w))) && ((w->a->kind == EX_COLUMN && !w->a->depth) || (w->b->kind == EX_COLUMN && !w->b->depth))) {
        const Expr *k = w->b->konst ? w->b : w->a;
        t->eq = true;
        t->small = k->kind == EX_LITERAL && k->lit.type == VT_INT && k->lit.u.i >= -1 && k->lit.u.i <= 1;
    }
    find_handles(p, t);
}

static bool is_or(const Expr *w) { return w->kind == EX_BINARY && w->op == OP_OR; }

/* The column and the value of w, `column = value`, NULL: something else. */
static const Expr *equal_column(const Expr *w, const Expr **value) {
    if (w->kind != EX_BINARY || w->op != OP_EQ) return NULL;
    for (int side = 0; side < 2; side++) {
        const Expr *c = bare(side ? w->b : w->a);
        *value = side ? w->a : w->b;
        if (c->kind == EX_COLUMN && !c->depth && (*value)->konst) return c;
    }
    return NULL;
}

/* The number of sides of w, if they are all equalities of column c of
 * collation coll; else 0. */
static int equal_sides(const Expr *w, const Expr *c, int coll) {
    const Expr *value;
    if (is_or(w)) {
        const int l = equal_sides(w->a, c, coll), r = l ? equal_sides(w->b, c, coll) : 0;
        return r ? l + r : 0;
    }
    const Expr *own = equal_column(w, &value);
    return own && own->col == c->col && w->coll == coll;
}

static bool compares(const Expr *w) { return w->kind == EX_BINARY && (w->op == OP_EQ || (w->op >= OP_LT && w->op <= OP_GE)); }

static void add_derived(Plan *p, const Expr *w) {
    if (p->nt == TERMS) return;
    Term *t = &p->t[p->nt++];
    *t = (Term){.w = w, .reads = reads(p->sc->sl, w), .derived = true};
    find_handles(p, t);
}

/* What two sides have in common: the same comparison (a = 1 AND … OR a = 1
 * AND …), or one that both allow (a < 1 OR a = 1: a <= 1). */
static void in_both(Plan *p, const Expr *x, const Expr *y) {
    if (x->kind == EX_BINARY && x->op == OP_AND) {
        in_both(p, x->a, y);
        in_both(p, x->b, y);
    } else if (y->kind == EX_BINARY && y->op == OP_AND) {
        in_both(p, x, y->a);
        in_both(p, x, y->b);
    } else if (compares(x) && compares(y) && x->coll == y->coll && expr_alike(x->a, y->a) && expr_alike(x->b, y->b)) {
        const bool lx = x->op == OP_LT || x->op == OP_LE, ly = y->op == OP_LT || y->op == OP_LE, ex = x->op == OP_EQ, ey = y->op == OP_EQ;
        if (x->op == y->op) {
            add_derived(p, x);
        } else if (ex || ey || lx == ly) {
            Expr *w = arena_alloc(p->sc->ctx->arena, sizeof *w);
            *w = *x;
            w->op = (ex ? ly : lx) ? OP_LE : OP_GE;
            add_derived(p, w);
        }
    }
}

/* (a, b) IN (…): each column has one of so many values. */
static void in_columns(Plan *p, const Expr *w) {
    if (w->negated || w->a->kind != EX_ROW || (w->sub && (w->sub->correlated || w->sub->compound || w->sub->nwin))) return;
    for (int i = 0; i < w->a->nargs && p->nt < TERMS; i++) {
        const Expr *c = w->a->args[i];
        Term *t = &p->t[p->nt];
        *t = (Term){.w = w, .reads = reads(p->sc->sl, w->a), .derived = true};
        add_handle(p, t, &t->h[0], c, H_IN, 0, false);
        if (!t->h[0].how) continue;
        t->h[0].many = 46;
        t->h[0].coll = expr_collation(c);
        p->nt++;
    }
}

void jc_more_terms(Plan *p) {
    const int own = p->nt;
    for (int i = 0; i < own; i++) {
        const Expr *w = p->t[i].w, *first = w, *value;
        if (p->t[i].derived || p->t[i].outer) continue;
        if (w->kind == EX_IN && w->rown) in_columns(p, w);
        if (!is_or(w)) continue;
        while (is_or(first)) first = first->a;
        const Expr *c = equal_column(first, &value);
        const int n = c ? equal_sides(w, c, first->coll) : 0;
        if (n && p->nt < TERMS) { /* (x = 1 OR x = 2: x IN (1, 2)) */
            add_derived(p, first);
            Term *t = &p->t[p->nt - 1];
            for (int h = 0; h < 2; h++) {
                if (t->h[h].how == H_EQ) t->h[h].how = H_IN, t->h[h].many = jc_l((uint64_t)n), t->h[h].autos = false;
            }
        }
        if (!is_or(w->a) && !is_or(w->b)) in_both(p, w->a, w->b);
    }
}

/* May the condition find rows of source s? */
bool jc_for_source(const Plan *p, const Term *t, int s) {
    return (t->reads >> s & 1) && (p->sc->fills[s] ? t->outer == s : !t->outer);
}

/* How t finds rows of source s by column c and an index on it, or NULL. */
const Handle *jc_handle(const Term *t, int s, int c) {
    for (int x = 0; x < 2; x++) {
        const Handle *h = &t->h[x];
        if (h->how && h->src == s && h->col == c && h->index) return h;
    }
    return NULL;
}
