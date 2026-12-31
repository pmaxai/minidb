/* What WHERE and ON can find rows by, for the planner of loops (joincost.c). */
#include "functions.h"
#include "inset.h"
#include "joincost_int.h"
#include "xvals.h"

/* Has e, a column, a constant's value by another condition? (side: it is one
 * of a comparison) */
static bool is_fixed(const FixedCols *f, const Expr *e, bool side) {
    if (e->kind != EX_COLUMN || e->depth || (f->blob && !side && e->aff == AFF_NONE)) return false;
    for (int i = 0; i < f->n; i++) {
        if (f->at[i]->col == e->col) return f->at[i] != e;
    }
    return false;
}

static bool is_comparison(const Expr *e) { return e->kind == EX_BINARY && (e->op == OP_IS || e->op == OP_EQ || e->op == OP_NE || (e->op >= OP_LT && e->op <= OP_GE)); }

/* The source that e, a column of this query, is of. */
static int source_of(const SourceList *sl, const Expr *e) {
    return sl->n == 1 && e->col == -1 ? 0 : access_src_of_col(sl, e->col); /* (-1: the rowid of the only table) */
}

/* x IS NULL, x IS NOT NULL. */
bool jc_is_null(const Expr *w) {
    return w->kind == EX_BINARY && (w->op == OP_IS || w->op == OP_ISNOT) && w->b->kind == EX_LITERAL && w->b->lit.type == VT_NULL && !w->b->bound;
}

/* … of a column that cannot be: SQLite drops such a condition (or knows
 * that it holds for no row). Not of one that comes from outside a folded
 * subquery: there it was not known to be such a column. */
static bool never_null(const Scan *sc, const Expr *w) {
    if (!jc_is_null(w) || w->a->kind != EX_COLUMN || w->a->depth || w->a->as) return false;
    const int s = source_of(sc->sl, w->a);
    if (s < 0 || (sc->fills && sc->fills[s]) || (sc->sl->n > 1 && sc->items[s].join == JOIN_LEFT)) return false; /* (SQLite: also of a LEFT JOIN that turned out to be none) */
    const Table *t = sc->sl->src[s].t;
    const int c = jc_column(sc, s, w->a);
    return c == t->ncols || (c >= 0 && t->cols[c].not_null);
}

/* The tables whose columns e names (but those that are fixed, and those of
 * `id IS NOT NULL`; f NULL: none); with a subquery that is not bound yet or
 * reads too much to have it listed (Select.outer), all. */
static uint32_t reads_but(const SourceList *sl, const Expr *e, const FixedCols *f) {
    if (!e || e->konst || (f && (is_fixed(f, e, false) || never_null(f->sc, e)))) return 0;
    if (e->kind == EX_COLUMN) {
        if (e->depth) return 0;
        const int s = source_of(sl, e);
        return s < 0 ? 0 : 1u << s;
    }
    if (e->kind == EX_MATCH && e->a && e->b && expr_fixed(e->b)) return reads_but(sl, e->a, NULL);
    if ((e->sub && (!e->sub->ran || e->sub->no_memo)) || e->win || e->kind == EX_MATCH || e->kind == EX_FTS_AUX) return UINT32_MAX;
    const bool sides = f && is_comparison(e);
    uint32_t r = (sides && is_fixed(f, e->a, true) ? 0 : reads_but(sl, e->a, f)) | reads_but(sl, e->c, f);
    if (!(sides && is_fixed(f, e->b, access_expr_aff(e->a) != AFF_TEXT))) r |= reads_but(sl, e->b, f);
    for (int i = 0; e->sub && i < e->sub->nouter; i++) r |= reads_but(sl, e->sub->outer[i], f);
    for (int i = 0; i < e->nargs; i++) r |= reads_but(sl, e->args[i], f);
    return r;
}

uint32_t access_reads(const SourceList *sl, const Expr *e) { return reads_but(sl, e, NULL); }

uint32_t access_sub_reads(const SourceList *sl, const Select *q) {
    uint32_t r = 0;
    if (!q->ran || (q->correlated && q->no_memo)) return UINT32_MAX;
    for (int i = 0; i < q->nouter; i++) r |= reads_but(sl, q->outer[i], NULL);
    return r;
}

uint32_t jc_reads(const Plan *p, const Expr *e) { return reads_but(p->sc->sl, e, &p->fixed); }

bool jc_is_fixed(const Plan *p, const Expr *e) { return is_fixed(&p->fixed, e, true); }

/* x IN (5), which SQLite's parser makes x = +5. */
static bool one_listed(const Expr *w) { return w->kind == EX_IN && !w->negated && !w->rown && !w->sub && w->nargs == 1 && w->args[0]->konst; }

static void fix(FixedCols *f, const Expr *c, const Expr *value) {
    if (c->kind != EX_COLUMN || c->depth || f->n == sizeof f->at / sizeof *f->at) return;
    for (int i = 0; i < f->n; i++) {
        if (f->at[i]->col == c->col) return;
    }
    if (access_expr_aff(value) >= 0) return;
    f->at[f->n++] = c;
    f->blob |= c->aff == AFF_NONE;
}

void jc_find_fixed(Plan *p, const Expr *w) {
    if (!w || w->factored) return;
    if (one_listed(w) && !w->coll) fix(&p->fixed, w->a, w->args[0]);
    if (w->kind != EX_BINARY) return;
    if (w->op == OP_AND) {
        jc_find_fixed(p, w->a);
        jc_find_fixed(p, w->b);
        return;
    }
    if (w->op != OP_EQ || w->rown || w->coll) return;
    if (w->b->konst) fix(&p->fixed, w->a, w->b);
    else if (w->a->konst) fix(&p->fixed, w->b, w->a);
}

/* The column of source s that e is (its number of columns: the rowid), or -1. */
int jc_column(const Scan *sc, int s, const Expr *e) {
    const SourceList *sl = sc->sl;
    if (e->kind != EX_COLUMN) return jc_item(sc, s, e);
    const int c = access_level_col(sl, s, e), ncols = sl->src[s].t->ncols;
    if (sl->n == 1 && e->kind == EX_COLUMN && !e->depth && e->col == -1) return ncols;
    return c >= 0 && c == sl->src[s].t->ipk ? ncols : c;
}

/* Is e a subquery that is not the same value all the time? */
static bool reads_rows(const Expr *e) { return e && e->sub && (e->rown || e->kind != EX_SUBQUERY || !e->sub->ran || e->sub->correlated || e->sub->no_memo); }

/* Are there subqueries in e other than e itself, one that gives a value? (A
 * lookup's key is evaluated for each round.) */
static bool has_sub(const Expr *e) {
    if (!e || (e->kind == EX_SUBQUERY && !e->rown)) return false;
    if (e->sub || reads_rows(e->a) || reads_rows(e->b) || has_sub(e->a) || has_sub(e->b) || has_sub(e->c)) return true;
    for (int i = 0; i < e->nargs; i++) {
        if (has_sub(e->args[i])) return true;
    }
    return false;
}

/* SQLite makes no automatic index on a column that an index starts with
 * already (though its collation may not fit). */
static bool leads(const Scan *sc, int s, int c) {
    Table *t = sc->sl->src[s].t;
    for (size_t k = 0; k < t->keys.len; k++) {
        if (t->keys.items[k].cols[0] == c) return true;
    }
    for (size_t k = 0; k < t->indexes.len; k++) {
        if (t->indexes.items[k].cols[0] == c) return true;
    }
    return !t->origin && xpath_has(sc->ctx->db, t, c, false);
}

static const Expr *bare(const Expr *e) { /* (w has the collation) */
    while (e->kind == EX_COLLATE) e = e->a;
    return e;
}

/* e, a side of w, as the column looked up by the other side(s), which read need. */
static void add_handle(const Plan *p, Term *t, Handle *h, const Expr *e, int how, uint32_t need, bool conv) {
    const SourceList *sl = p->sc->sl;
    e = bare(e);
    int item = -1, s = 0;
    while (e->kind != EX_COLUMN && item < 0 && s < sl->n) item = jc_item(p->sc, s++, e);
    if (e->kind == EX_COLUMN ? e->depth : item < 0) return;
    s = item >= 0 ? s - 1 : source_of(sl, e);
    if (s < 0 || (need >> s & 1) || (p->sc->fills[s] ? t->outer != s : t->outer)) return;
    const int c = item >= 0 ? item : jc_column(p->sc, s, e);
    const bool rowid = c == sl->src[s].t->ncols;
    *h = (Handle){.src = s, .col = c, .how = how, .need = need, .index = rowid || !conv, .coll = t->w->kind == EX_BETWEEN ? t->w->coll_lo : t->w->coll,
                   .autos = how == H_EQ && item < 0 && !rowid && !conv && !t->derived && !sl->src[s].t->of_step && !leads(p->sc, s, c) && !(c < sl->src[s].t->ncols && sl->src[s].t->cols[c].worked)};
}

/* The same for every row, as SQLite finds before it plans? */
static bool says_nothing(const Plan *p, const Expr *w) {
    if (w->konst || never_null(p->sc, w)) return true;
    if ((w->kind != EX_BINARY && w->kind != EX_UNARY && (w->kind != EX_FUNC || !w->fdef || w->fdef->nondet || w->win || !w->nargs)) || w->sub || w->agg) return false;
    for (int i = 0; i < w->nargs; i++) {
        if (!says_nothing(p, w->args[i])) return false;
    }
    return (!w->a || says_nothing(p, w->a)) && (!w->b || says_nothing(p, w->b));
}

static bool is_whole(const Expr *e, bool zero) { return e->kind == EX_LITERAL && e->lit.type == VT_INT && (e->lit.u.i == 0) == zero; }

static bool is_func(const Expr *w, const char *name) { return w->kind == EX_FUNC && w->fdef && w->nargs && !w->win && strcmp(w->fdef->name, name) == 0; }

/* SQLite 3.55 (not yet 3.45) plans with x for 0 OR x, and for 5 IS NULL OR x,
 * where that is all of a condition: (0 OR x) OR y stays as it is, and what
 * comes of 0 OR (x AND y) is no longer taken apart. unlikely(x) finds what x
 * does (likely(x) would be too much). */
const Expr *jc_parsed(Arena *a, const Expr *w) {
    if (!w) return w;
    if (is_func(w, "unlikely") || is_func(w, "likelihood")) return jc_parsed(a, w->args[0]);
    if (w->kind != EX_BINARY) return w;
    if (jc_is_null(w)) {
        const Expr *of = w->a;
        while (of->kind == EX_UNARY && (of->op == OP_NEG || of->op == OP_POS)) of = of->a;
        if (of->kind != EX_LITERAL || of->lit.type == VT_NULL) return w;
        Expr *x = arena_alloc(a, sizeof *x);
        *x = (Expr){.kind = EX_LITERAL, .off = w->off, .end = w->end, .konst = true, .lit = v_int(w->op == OP_ISNOT)};
        return x;
    }
    if (w->op != OP_AND && w->op != OP_OR) return w;
    const bool or = w->op == OP_OR;
    const Expr *l = jc_parsed(a, w->a), *r = jc_parsed(a, w->b);
    if (is_whole(l, or) || is_whole(r, !or)) return r;
    if (is_whole(r, or) || is_whole(l, !or)) return l;
    return w;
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

/* … as the condition t has it (that of a LEFT JOIN keeps the columns). */
static uint32_t reads(const Plan *p, const Term *t, const Expr *e) { return reads_but(p->sc->sl, e, t->outer ? NULL : &p->fixed); }

static uint32_t side_reads(const Plan *p, const Term *t, const Expr *e) { return !t->outer && jc_is_fixed(p, e) ? 0 : reads(p, t, e); }

/* Does a comparison with other change x's values first, so that no index has them? */
static bool converted(const Expr *x, const Expr *other) {
    x = bare(x);
    return access_conv_col(x->kind == EX_COLUMN ? x->aff : expr_affinity_of(x), other);
}

/* … with the values of a subquery (x IN (SELECT …))? */
static bool in_converted(const Expr *x, const Select *q) {
    if (!q || !q->res || q->nres != 1) return false;
    const int own = expr_affinity_of(bare(x)), with = in_affinity(own, expr_affinity_of(q->res[0]));
    return with == AFF_TEXT ? own != AFF_TEXT : is_numeric_aff(with) && !is_numeric_aff(own);
}

static void find_handles(const Plan *p, Term *t) {
    const Expr *w = t->w;
    const bool eq = access_is_equal(w);
    if (eq || (w->kind == EX_BINARY && w->op >= OP_LT && w->op <= OP_GE)) {
        if (has_sub(w->a) || has_sub(w->b)) return;
        const uint32_t ra = side_reads(p, t, w->a), rb = side_reads(p, t, w->b);
        const bool less = w->op == OP_LT || w->op == OP_LE;
        add_handle(p, t, &t->h[0], w->a, eq ? H_EQ : less ? H_BELOW : H_ABOVE, rb, converted(w->a, w->b));
        if (t->outer || !jc_is_fixed(p, bare(w->b))) add_handle(p, t, &t->h[1], w->b, eq ? H_EQ : less ? H_ABOVE : H_BELOW, ra, converted(w->b, w->a));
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
        if (null && w->op == OP_ISNOT && t->h[0].col == p->sc->sl->src[t->h[0].src].t->ncols) t->h[0] = (Handle){0}; /* (the rowid: SQLite looks for none) */
        if (null && w->a->kind == EX_COLUMN) t->h[0].coll = expr_collation(w->a), t->h[0].index = true;
    } else if (w->kind == EX_BETWEEN && !w->negated && !w->rown && w->coll_lo == w->coll_hi && !has_sub(w)) {
        const uint32_t lo = reads(p, t, w->b), hi = reads(p, t, w->c);
        add_handle(p, t, &t->h[0], w->a, H_BETWEEN, lo | hi, false);
        if (!t->h[0].how) add_handle(p, t, &t->h[0], w->a, H_ABOVE, lo, false); /* (the other bound is of the same table) */
        if (!t->h[0].how) add_handle(p, t, &t->h[0], w->a, H_BELOW, hi, false);
    } else if (starts_alike(w)) {
        add_handle(p, t, &t->h[0], w->a, H_BETWEEN, 0, false);
        t->h[0].coll = w->glob ? COLL_BINARY : COLL_NOCASE;
    } else if (w->kind == EX_IN && !w->negated && !w->rown) {
        uint32_t need = w->sub ? access_sub_reads(p->sc->sl, w->sub) : 0;
        for (int i = 0; i < w->nargs; i++) need |= reads(p, t, w->args[i]);
        add_handle(p, t, &t->h[0], w->a, one_listed(w) ? H_EQ : H_IN, need, in_converted(w->a, w->sub));
        if (one_listed(w)) return;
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

/* likelihood(x, 0.1), unlikely(x), likely(x): x, and how likely that is said to be. */
static const Expr *with_odds(const Expr *w, bool *said, int *odds) {
    enum { SURE = 134217728 }; /* (L 270) */
    *said = false;
    *odds = 0;
    while (is_func(w, "unlikely") || is_func(w, "likely") || is_func(w, "likelihood")) {
        double x = is_func(w, "unlikely") ? 0.0625 : 0.9375;
        if (w->nargs == 2 && w->args[1]->kind == EX_LITERAL) x = w->args[1]->lit.type == VT_REAL ? w->args[1]->lit.u.r : (double)w->args[1]->lit.u.i;
        if (!*said) *odds = jc_l((uint64_t)(x * SURE)) - 270;
        *said = true;
        w = w->args[0];
    }
    return w;
}

void jc_add_terms(Plan *p, const Expr *w, int outer, bool derived) {
    if (!w) return;
    bool said;
    int odds;
    w = with_odds(w, &said, &odds);
    if (w->kind == EX_BINARY && w->op == OP_AND) {
        jc_add_terms(p, w->a, outer, derived);
        jc_add_terms(p, w->b, outer, derived);
        return;
    }
    w = jc_parsed(p->sc->ctx->arena, w);
    if (p->nt == TERMS || w->factored || says_nothing(p, w)) return; /* (SQLite does not see what the sides of an OR have in common) */
    Term *t = &p->t[p->nt++];
    *t = (Term){.w = w, .outer = outer, .derived = derived, .lowers = p->own ? 1 : lowers(w), .said = said, .odds = odds};
    t->reads = reads(p, t, w) | (outer ? 1u << outer : 0);
    if (w->kind == EX_BINARY && (w->op == OP_EQ || (w->op == OP_IS && !jc_is_null(w))) && ((w->a->kind == EX_COLUMN && !w->a->depth) || (w->b->kind == EX_COLUMN && !w->b->depth))) {
        const Expr *k = w->b->konst ? w->b : w->a;
        t->eq = true;
        t->small = k->kind == EX_LITERAL && k->lit.type == VT_INT && k->lit.u.i >= -1 && k->lit.u.i <= 1;
    } else if (one_listed(w) && w->a->kind == EX_COLUMN && !w->a->depth) {
        const Value *v = w->args[0]->kind == EX_LITERAL ? &w->args[0]->lit : NULL;
        t->eq = true;
        t->small = v && v->type == VT_INT && v->u.i >= -1 && v->u.i <= 1;
    }
    find_handles(p, t);
    t->eq = t->eq || (t->h[0].how == H_EQ && t->h[0].col > p->sc->sl->src[t->h[0].src].t->ncols) || (t->h[1].how == H_EQ && t->h[1].col > p->sc->sl->src[t->h[1].src].t->ncols);
    for (int x = 0; x < 2 && derived; x++) { /* (a = b and b = 1 is a = 1 already, where b is fixed; then what else equals b is not known to equal a) */
        const Handle *h = &t->h[x];
        for (int i = 0; i < 2 * (p->nt - 1) && h->how == H_EQ; i++) {
            const Handle *o = &p->t[i / 2].h[i % 2];
            if (o->how != H_EQ || o->src != h->src || o->col != h->col || o->need || o->coll != h->coll || p->t[i / 2].outer) continue;
            p->nt--;
            return;
        }
    }
}

static bool is_or(const Expr *w) { return w->kind == EX_BINARY && w->op == OP_OR; }

/* Is there a copy of w with its sides exchanged, as SQLite makes one of two
 * columns? */
static bool has_twin(const Plan *p, const Expr *w) {
    return w->kind == EX_BINARY && (w->op == OP_EQ || w->op == OP_IS || (w->op >= OP_LT && w->op <= OP_GE)) && !w->rown && bare(w->a)->kind == EX_COLUMN &&
           bare(w->b)->kind == EX_COLUMN && !jc_is_fixed(p, bare(w->b));
}

enum { SIDES = 32 };

static int list_sides(const Expr *w, const Expr **at, int n) {
    if (is_or(w)) return list_sides(w->b, at, list_sides(w->a, at, n));
    if (n < SIDES) at[n] = w;
    return n + 1;
}

/* The table of the column that e is, or -1. */
static int column_of(const Plan *p, const Expr *e) {
    e = bare(e);
    return e->kind == EX_COLUMN && !e->depth ? source_of(p->sc->sl, e) : -1;
}

/* Is side w `c = value` without a conversion of the value? */
static const Expr *value_for(const Expr *w, const Expr *c) {
    for (int side = 0; side < 2; side++) {
        const Expr *own = bare(side ? w->b : w->a), *value = side ? w->a : w->b;
        if (own->kind != EX_COLUMN || own->depth || own->col != c->col) continue;
        const int aff = access_expr_aff(value);
        return aff < 0 || aff == c->aff ? value : NULL;
    }
    return NULL;
}

/* x = 1 OR x = y, a column in every side: x IN (1, y); NULL: there is none.
 * SQLite tries the first column that stands on the left of a side, or on
 * the right (from the last side on), then the first of another table. */
static Expr *as_list(const Plan *p, const Expr *w) {
    const Expr *at[SIDES], *first[2 * SIDES], *value[SIDES];
    const int n = list_sides(w, at, 0);
    int nfirst = 0, tried = -1;
    if (n > SIDES) return NULL;
    for (int i = 0; i < n; i++) {
        if (at[i]->kind != EX_BINARY || at[i]->op != OP_EQ || at[i]->rown || at[i]->coll != at[0]->coll) return NULL;
        const Expr *c = column_of(p, at[i]->a) >= 0 ? bare(at[i]->a) : bare(at[i]->b);
        if (column_of(p, c) >= 0) first[nfirst++] = c;
    }
    for (int i = n; i--;) {
        if (has_twin(p, at[i]) && column_of(p, at[i]->b) >= 0) first[nfirst++] = bare(at[i]->b);
    }
    for (int i = 0, tries = 0; i < nfirst && tries < 2; i++) {
        int m = 0;
        const int s = column_of(p, first[i]);
        if (s == tried) continue;
        bool there = true; /* (the table is in every side) */
        for (int j = 0; j < n; j++) there = there && (column_of(p, at[j]->a) == s || column_of(p, at[j]->b) == s);
        if (!there) continue;
        tried = s;
        tries++;
        while (m < n && (value[m] = value_for(at[m], first[i])) != NULL) m++;
        if (m < n) continue;
        int twins = 0;
        for (int j = 0; j < n; j++) twins += has_twin(p, at[j]);
        if (twins && twins < n && jc_column(p->sc, s, first[i]) == p->sc->sl->src[s].t->ncols) return NULL; /* (one lookup after the other costs SQLite a bit less) */
        Arena *a = p->sc->ctx->arena;
        Expr *in = arena_alloc(a, sizeof *in);
        *in = (Expr){.kind = EX_IN, .a = (Expr *)first[i], .args = arena_alloc(a, sizeof *in->args * (size_t)n), .nargs = n, .coll = at[0]->coll, .off = w->off, .end = w->end};
        for (int j = 0; j < n; j++) in->args[j] = (Expr *)value[j];
        return in;
    }
    return NULL;
}

static bool compares(const Expr *w) { return w->kind == EX_BINARY && (w->op == OP_EQ || (w->op >= OP_LT && w->op <= OP_GE)); }

static void add_derived(Plan *p, const Expr *w, int outer) {
    if (p->nt == TERMS) return;
    Term *t = &p->t[p->nt++];
    *t = (Term){.w = w, .outer = outer};
    t->reads = reads(p, t, w) | (outer ? 1u << outer : 0);
    find_handles(p, t); /* (an automatic index can be made for it) */
    t->derived = true;
}

/* What two sides have in common: the same comparison (a = 1 AND … OR a = 1
 * AND …), or one that both allow (a < 1 OR a = 1: a <= 1). */
static void in_both(Plan *p, const Expr *x, const Expr *y, int outer) {
    if (x->kind == EX_BINARY && x->op == OP_AND) {
        in_both(p, x->a, y, outer);
        in_both(p, x->b, y, outer);
    } else if (y->kind == EX_BINARY && y->op == OP_AND) {
        in_both(p, x, y->a, outer);
        in_both(p, x, y->b, outer);
    } else if (compares(x) && compares(y) && x->coll == y->coll && expr_same(x->a, y->a) && expr_same(x->b, y->b)) {
        const bool lx = x->op == OP_LT || x->op == OP_LE, ly = y->op == OP_LT || y->op == OP_LE, ex = x->op == OP_EQ, ey = y->op == OP_EQ;
        if (x->op == y->op) {
            add_derived(p, x, outer);
        } else if (ex || ey || lx == ly) {
            Expr *w = arena_alloc(p->sc->ctx->arena, sizeof *w);
            *w = *x;
            w->op = (ex ? ly : lx) ? OP_LE : OP_GE;
            add_derived(p, w, outer);
        }
    }
}

/* (a, b) IN (…): each column has one of so many values. */
static void in_columns(Plan *p, int of) {
    const Expr *w = p->t[of].w;
    const int outer = p->t[of].outer;
    if (w->negated || w->a->kind != EX_ROW || (w->sub && (w->sub->correlated || w->sub->compound || w->sub->nwin))) return;
    for (int i = 0; i < w->a->nargs && p->nt < TERMS; i++) {
        const Expr *c = w->a->args[i];
        Term *t = &p->t[p->nt];
        *t = (Term){.w = w, .outer = outer, .derived = true};
        t->reads = reads(p, t, w->a) | (outer ? 1u << outer : 0);
        add_handle(p, t, &t->h[0], c, H_IN, 0, false);
        if (!t->h[0].how) continue;
        t->h[0].many = 46;
        t->of = of + 1;
        t->h[0].coll = expr_collation(c);
        p->nt++;
    }
}

/* Columns equal to one that a term from the number `from` on, which says what
 * an OR of equalities does, has the values for, have those, too. */
static void equal_lists(Plan *p, int own, int from) {
    for (int i = from; i < p->nt; i++) {
        for (int j = 0; j < 4 * own; j++) {
            const Handle *in = &p->t[i].h[j % 2], *eq = p->t[j / 4].h;
            const int side = j / 2 % 2;
            if (in->how < H_EQ || p->t[i].outer || p->t[j / 4].outer || p->nt == TERMS) continue;
            if (eq[0].how != H_EQ || eq[1].how != H_EQ || eq[side].src != in->src || eq[side].col != in->col || eq[0].coll || eq[0].other) continue;
            const Handle *to = &eq[!side];
            bool known = in->need >> to->src & 1;
            for (int x = 0; x < 2 * p->nt; x++) known |= p->t[x / 2].h[x % 2].how == in->how && p->t[x / 2].h[x % 2].need == in->need && p->t[x / 2].h[x % 2].src == to->src && p->t[x / 2].h[x % 2].col == to->col;
            if (known) continue;
            Term *t = &p->t[p->nt++];
            *t = (Term){.w = p->t[i].w, .reads = 1u << to->src | in->need, .derived = true};
            t->h[0] = *in;
            t->h[0].src = to->src;
            t->h[0].col = to->col;
            t->h[0].index = to->index;
        }
    }
}

/* Is b among the columns that term i, column = column, says equal? *z: the other one. */
static bool says_equal(const Plan *p, int i, const Handle *b, const Handle **z) {
    const Term *t = &p->t[i];
    if (t->derived || t->outer || t->h[0].how != H_EQ || t->h[1].how != H_EQ || t->h[0].coll || t->h[0].other) return false;
    for (int s = 0; s < 2; s++) {
        if (t->h[s].src != b->src || t->h[s].col != b->col) continue;
        *z = &t->h[!s];
        return true;
    }
    return false;
}

/* a.x = b.y and b.y = c.z: SQLite, which goes on from c.z to all it is equal
 * to, comes back to b.y, so that a.x = b.y is found by the second condition,
 * too, and the first, which that loop has not used, lets fewer rows through. */
static void equal_twins(Plan *p, int own) {
    for (int i = 0; i < own; i++) {
        for (int s = 0; s < 2 && p->nt < TERMS; s++) {
            const Handle *a = &p->t[i].h[s], *b = &p->t[i].h[!s], *z;
            if (!says_equal(p, i, b, &z)) continue;
            bool on = false;
            for (int j = 0; j < own && !on; j++) on = j != i && says_equal(p, j, b, &z) && z->src != a->src;
            if (!on) continue;
            Term *t = &p->t[p->nt++];
            *t = (Term){.w = p->t[i].w, .reads = p->t[i].reads, .derived = true};
            t->h[0] = *a;
            t->h[0].autos = false;
        }
    }
}

/* x BETWEEN a.y AND b.z finds rows of a and of b, too: a.y <= x, b.z >= x. */
static void between_columns(Plan *p, int of) {
    const Expr *w = p->t[of].w;
    if (w->kind != EX_BETWEEN || w->negated || w->rown) return;
    for (int i = 0; i < 2 && p->nt < TERMS; i++) {
        const Expr *c = i ? w->c : w->b;
        if (column_of(p, c) < 0) continue;
        Expr *x = arena_alloc(p->sc->ctx->arena, sizeof *x);
        *x = (Expr){.kind = EX_BINARY, .op = i ? OP_GE : OP_LE, .a = (Expr *)c, .b = w->a, .coll = i ? w->coll_hi : w->coll_lo, .off = w->off, .end = w->end};
        add_derived(p, x, p->t[of].outer);
        p->t[p->nt - 1].h[1] = (Handle){0};
        p->t[p->nt - 1].of = of + 1;
    }
}

void jc_more_terms(Plan *p) {
    const int own = p->nt;
    equal_twins(p, own);
    for (int i = 0; i < own; i++) {
        const Expr *w = p->t[i].w;
        if (p->t[i].derived) continue;
        between_columns(p, i);
        if (w->kind == EX_IN && w->rown) in_columns(p, i);
        if (!is_or(w)) continue;
        const Expr *in = as_list(p, w);
        if (in && p->nt < TERMS) {
            add_derived(p, in, p->t[i].outer);
            p->t[p->nt - 1].of = i + 1;
        }
        if (!is_or(w->a) && !is_or(w->b) && !has_twin(p, w->a) && !has_twin(p, w->b)) in_both(p, w->a, w->b, p->t[i].outer);
    }
    equal_lists(p, own, own);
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
