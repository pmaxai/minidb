/* A join's conditions: which hold by the way the rows were found, what they
 * say about other tables' columns, about the outermost table alone, and
 * about LEFT JOINs (access_terms, access_derive, access_plan_outer,
 * access_drop_fills in exec_int.h). */
#include "astwalk.h"
#include "colcache.h"
#include "colindex.h"
#include "exec_int.h"
#include "narrow_int.h"
#include "xvals.h"

#include <string.h>

enum { TERMS = 32, MORE = 24, BIG_ROWS = ROWS_FROM(2048) };

/* ---- the conditions one by one ---- */

struct JoinTerms {
    const Expr *where;
    const Expr *w[TERMS]; /* the AND terms of WHERE, then those of each ON */
    int from[TERMS + 1];  /* 0: WHERE, else the number of the FROM item */
    int n;
    uint32_t of_item[TERMS + 1]; /* the bits of WHERE's terms, of each ON's (those of items past that: from tells) */
    const Expr *more[MORE]; /* terms that follow from w[of[i]] and equalities (access_derive) */
    int of[MORE], nmore;    /* (of: -1: which one is not said) */
    uint32_t makes;         /* the bits of those that make texts or the like for each row */
};

/* Does computing e take memory, all of which can go when it is done? */
static bool makes(const Expr *e, bool *plain) {
    if (!e || e->konst) return false;
    if (e->sub || e->win || e->kind == EX_MATCH || e->kind == EX_FTS_AUX) return *plain = false;
    bool any = e->kind == EX_FUNC || e->kind == EX_CAST || (e->kind == EX_BINARY && (e->op == OP_CONCAT || e->op == OP_PTR || e->op == OP_PTR2));
    any |= makes(e->a, plain);
    any |= makes(e->b, plain);
    any |= makes(e->c, plain);
    for (int i = 0; i < e->nargs; i++) any |= makes(e->args[i], plain);
    return any;
}

static bool split(struct JoinTerms *t, const Expr *w, int from) {
    if (!w) return true;
    if (w->kind == EX_BINARY && w->op == OP_AND) return split(t, w->a, from) && split(t, w->b, from);
    if (t->n == TERMS) return false;
    t->from[t->n] = from;
    t->w[t->n++] = w;
    return true;
}

void access_terms(Scan *sc, const Expr *where) {
    struct JoinTerms *t = arena_alloc(sc->ctx->arena, sizeof *t);
    t->where = where;
    bool all = sc->sl->n <= 64 && split(t, where, 0);
    for (int j = 1; j < sc->sl->n && all; j++) all = split(t, sc->items[j].on, j);
    for (int i = 0; i < t->n; i++) {
        if (t->from[i] <= TERMS) t->of_item[t->from[i]] |= 1u << i;
        bool plain = true;
        if (makes(t->w[i], &plain) && plain) t->makes |= 1u << i;
    }
    sc->terms = all ? t : NULL;
}

uint32_t access_term_bit(const Scan *sc, const Expr *w) {
    const struct JoinTerms *t = sc->terms;
    if (!t || !w) return 0;
    for (int i = 0; i < t->n; i++) {
        if (t->w[i] == w) return 1u << i;
    }
    for (int i = 0; i < t->nmore; i++) {
        if (t->more[i] == w) return t->of[i] < 0 ? 0 : 1u << t->of[i];
    }
    return 0;
}

bool access_only_terms(const Scan *sc, int k, uint32_t bits) {
    const struct JoinTerms *t = sc->terms;
    if (!t) return false;
    for (int i = 0; i < t->n; i++) {
        if ((access_reads(sc->sl, t->w[i]) >> k & 1) && !(bits >> i & 1)) return false;
    }
    return bits != 0;
}

uint32_t access_held_found(const Scan *sc) {
    return (sc->unsure ? 0 : sc->by_paths) | (sc->loose ? 0 : sc->by_bounds) | sc->by_lists | (sc->outer && sc->outer->exact ? sc->by_outer : 0);
}

/* The conditions that hold for the current rows because of how they were
 * found, or because they were tested early. */
static uint32_t held(const Scan *sc) { return access_held_found(sc) | sc->by_early; }

bool access_term(const Scan *sc, int i, const Expr **w, int *from) {
    const struct JoinTerms *t = sc->terms;
    if (!t || i >= t->n) return false;
    *w = t->w[i];
    *from = t->from[i];
    return true;
}

bool access_where_holds(const Scan *sc) {
    const struct JoinTerms *t = sc->terms;
    return t && !sc->rj && !(t->of_item[0] & ~held(sc));
}

bool access_term_makes(const Scan *sc, uint32_t bit) { return sc->terms && sc->terms->makes & bit; }

static bool test_apart(EvalCtx *ctx, const Expr *w, bool *yes) {
    const TermArena was = term_arena_begin(ctx);
    const bool ok = eval_test(ctx, w, false, yes);
    term_arena_end(ctx, was);
    return ok;
}

/* The terms of item (0: WHERE) that do not hold already: 1 all are true, 0
 * not, -1 an error. */
static int terms_pass(const Scan *sc, EvalCtx *ctx, int item) {
    const struct JoinTerms *t = sc->terms;
    bool yes;
    for (uint32_t left = (item <= TERMS ? t->of_item[item] : UINT32_MAX) & ~held(sc); left; left &= left - 1) {
        const int i = __builtin_ctz(left);
        if (i >= t->n) break;
        if (t->from[i] != item) continue;
        if (!(t->makes >> i & 1 ? test_apart(ctx, t->w[i], &yes) : eval_test(ctx, t->w[i], false, &yes))) return -1;
        if (!yes) return 0;
    }
    return 1;
}

int access_on_passes(Scan *sc, int item) {
    bool yes;
    if (sc->terms) return terms_pass(sc, sc->ctx, item);
    if (!sc->items[item].on) return 1;
    return eval_test(sc->ctx, sc->items[item].on, false, &yes) ? yes : -1;
}

bool scan_where_ok(const Scan *sc, EvalCtx *ctx, Expr *where, bool *keep) {
    if (sc->sl->n < 2 || sc->rj || !sc->terms || sc->terms->where != where) return where_ok(ctx, where, keep);
    const int pass = terms_pass(sc, ctx, 0);
    *keep = pass == 1;
    return pass >= 0;
}

static Expr *and_also(Arena *a, Expr *chain, Expr *w) {
    if (!chain) return w;
    Expr *e = arena_alloc(a, sizeof *e);
    e->kind = EX_BINARY;
    e->op = OP_AND;
    e->a = chain;
    e->b = w;
    return e;
}

/* ---- terms that follow ----
 * a.x = b.y AND b.y < 5 gives a.x < 5: an index on a.x, or an outer loop
 * over a, can use what the query says about b (SQLite's "transitive
 * constraints"). */

static bool num_aff(int a) { return a == AFF_NUMERIC || a == AFF_INTEGER || a == AFF_REAL; }

static bool plain_col(const Expr *e) { return e && e->kind == EX_COLUMN && e->depth == 0; }

/* col = col between two tables, whose values then compare alike with any
 * constant: the same affinity, or both numeric ones, no collation. */
static bool equal_cols(const SourceList *sl, const Expr *w) {
    if (!access_is_equal(w) || w->coll || !plain_col(w->a) || !plain_col(w->b)) return false;
    if (w->a->aff != w->b->aff && !(num_aff(w->a->aff) && num_aff(w->b->aff))) return false;
    return access_src_of_col(sl, w->a->col) != access_src_of_col(sl, w->b->col);
}

/* The column a term compares (=, <, <=, >, >=, BETWEEN, IN) with values that
 * are the same for all rows, constants or an enclosing query's: where it
 * stands in w. */
static Expr *const *const_term(const Expr *w) {
    if (w->coll || w->negated || w->rown) return NULL;
    if (w->kind == EX_BETWEEN) return plain_col(w->a) && expr_fixed(w->b) && expr_fixed(w->c) ? &w->a : NULL;
    if (w->kind == EX_IN) {
        if (!plain_col(w->a)) return NULL;
        if (w->sub) return narrow_sub_fixed(w->sub) ? &w->a : NULL; /* (one set for all rows) */
        if (w->nargs < 1) return NULL;
        for (int i = 0; i < w->nargs; i++) {
            if (!expr_fixed(w->args[i])) return NULL;
        }
        return &w->a;
    }
    if (w->kind != EX_BINARY || !(w->op == OP_EQ || (w->op >= OP_LT && w->op <= OP_GE))) return NULL;
    for (int side = 0; side < 2; side++) {
        const Expr *k = side ? w->a : w->b;
        if (!plain_col(side ? w->b : w->a)) continue;
        if (expr_fixed(k)) return side ? &w->b : &w->a;
    }
    return NULL;
}

static bool can_look_up(const SourceList *sl, const Expr *col) {
    const int s = access_src_of_col(sl, col->col);
    if (s < 0) return false;
    const Table *t = sl->src[s].t;
    const int c = col->col - sl->src[s].base;
    return c == t->ncols || c == t->ipk || colidx_of(t, c);
}

/* Is the column in an index, behind others perhaps (a.k = b.k AND a.j < 5)? */
static bool is_indexed(const Scan *sc, const Expr *col) {
    const SourceList *sl = sc->sl;
    if (can_look_up(sl, col)) return true;
    const int s = access_src_of_col(sl, col->col);
    Table *t = s < 0 ? NULL : sl->src[s].t;
    for (size_t i = 0; t && i < t->keys.len + t->indexes.len; i++) {
        const TableKey *k = i < t->keys.len ? &t->keys.items[i] : &t->indexes.items[i - t->keys.len];
        for (int j = 0; j < k->n; j++) {
            if (k->cols[j] == col->col - sl->src[s].base) return true;
        }
    }
    return t && !t->origin && xpath_has(sc->ctx->db, t, col->col - sl->src[s].base, true);
}

static bool same_pair(const Expr *w, const Expr *x, const Expr *y) {
    return w->kind == EX_BINARY && (w->op == OP_EQ || w->op == OP_IS) && ((expr_same(w->a, x) && expr_same(w->b, y)) || (expr_same(w->a, y) && expr_same(w->b, x)));
}

/* Is w one of the terms of where (NULL: not asked)? */
static bool written_in(const Expr *where, const Expr *w) {
    if (!where || w == where) return true;
    if (where->kind == EX_BINARY && where->op == OP_AND) return written_in(where->a, w) || written_in(where->b, w);
    return expr_alike(where, w);
}

/* a.x = b.y AND b.y = c.z (or an expression on other tables; <, <=, >, >=
 * too) gives a.x = c.z: a loop over a needs c alone. at: the column in w that eq[0..neq) have
 * others for; chain: the terms found so far. */
static Expr *derive_equal(Scan *sc, const Expr *written, const Expr *w, const Expr *at, const Expr *other, const Expr *const *eq, int neq, Expr *chain) {
    const SourceList *sl = sc->sl;
    struct JoinTerms *t = sc->terms;
    const uint32_t there = access_reads(sl, other) | (w->kind == EX_BETWEEN ? access_reads(sl, w->c) : 0);
    if (!there || there == UINT32_MAX || expr_has_subquery(other) || (w->kind == EX_BETWEEN && expr_has_subquery(w->c))) return chain;
    const Expr *reach[TERMS + 1] = {at};
    bool hidden[TERMS + 1] = {w->factored || !written_in(written, w)}; /* (what the sides of an OR have in common led there: the planner is not to know, as SQLite) */
    int n = 1;
    for (int r = 0; r < n; r++) {
        for (int j = 0; j < 2 * neq; j++) {
            const Expr *from = j % 2 ? eq[j / 2]->b : eq[j / 2]->a, *to = j % 2 ? eq[j / 2]->a : eq[j / 2]->b;
            bool known = from->col != reach[r]->col;
            for (int x = 0; x < n && !known; x++) known = reach[x]->col == to->col;
            if (known || n > TERMS || t->nmore == MORE) continue;
            hidden[n] = hidden[r] || eq[j / 2]->factored;
            const bool factored = hidden[n];
            reach[n++] = to;
            if (there >> access_src_of_col(sl, to->col) & 1 || (!is_indexed(sc, to) && !((w->op == OP_EQ || w->op == OP_IS) && plain_col(other) && is_indexed(sc, other)))) continue;
            for (int x = 0; x < t->n + t->nmore && !known; x++) known = same_pair(x < t->n ? t->w[x] : t->more[x - t->n], to, other);
            if (known) continue;
            Expr *e = arena_alloc(sc->ctx->arena, sizeof *e);
            *e = *w;
            e->a = (Expr *)(at == w->a ? to : other);
            e->b = (Expr *)(at == w->a ? other : to);
            e->factored = factored;
            chain = and_also(sc->ctx->arena, chain, e);
            t->of[t->nmore] = -1;
            t->more[t->nmore++] = e;
        }
    }
    return chain;
}

void access_derive(Scan *sc, const Expr *written) {
    const SourceList *sl = sc->sl;
    struct JoinTerms *t = sc->terms;
    sc->derived = NULL;
    if (!t) return;
    const Expr *eq[TERMS];
    int neq = 0, consts = 0;
    for (int i = 0; i < t->n; i++) {
        if (sc->fills[t->from[i]]) continue; /* (it holds only where that LEFT JOIN found a row) */
        if (equal_cols(sl, t->w[i])) eq[neq++] = t->w[i];
        else if (const_term(t->w[i])) consts++;
    }
    if (!neq) return;
    Arena *a = sc->ctx->arena;
    Expr *chain = NULL;
    for (int i = 0; i < t->n && consts; i++) {
        Expr *const *at = sc->fills[t->from[i]] || equal_cols(sl, t->w[i]) ? NULL : const_term(t->w[i]);
        if (!at) continue;
        const Expr *reach[TERMS + 1] = {*at}; /* the columns equal to it */
        bool hidden[TERMS + 1] = {t->w[i]->factored || (!t->from[i] && !written_in(written, t->w[i]))};
        int n = 1;
        for (int r = 0; r < n; r++) {
            for (int j = 0; j < neq; j++) {
                for (int side = 0; side < 2; side++) {
                    const Expr *from = side ? eq[j]->b : eq[j]->a, *to = side ? eq[j]->a : eq[j]->b;
                    bool known = from->col != reach[r]->col;
                    for (int x = 0; x < n && !known; x++) known = reach[x]->col == to->col;
                    if (known || n > TERMS || t->nmore == MORE) continue;
                    hidden[n] = hidden[r] || eq[j]->factored;
                    const bool factored = hidden[n];
                    reach[n++] = to;
                    if (!is_indexed(sc, to)) continue;
                    Expr *w = arena_alloc(a, sizeof *w);
                    *w = *t->w[i];
                    if (at == &t->w[i]->a) w->a = (Expr *)to;
                    else w->b = (Expr *)to;
                    w->factored = factored;
                    chain = and_also(a, chain, w);
                    t->of[t->nmore] = i;
                    t->more[t->nmore++] = w;
                }
            }
        }
    }
    for (int i = 0; i < t->n; i++) {
        const Expr *w = t->w[i], *own = t->from[i] ? NULL : written;
        if (sc->fills[t->from[i]]) continue;
        if (w->kind == EX_BETWEEN && !w->negated && !w->rown && !w->coll_lo && !w->coll_hi && plain_col(w->a)) chain = derive_equal(sc, own, w, w->a, w->b, eq, neq, chain);
        if (w->kind != EX_BINARY || (w->op != OP_EQ && w->op != OP_IS && !(w->op >= OP_LT && w->op <= OP_GE)) || w->coll || w->rown || w->konst) continue;
        if (plain_col(w->a)) chain = derive_equal(sc, own, w, w->a, w->b, eq, neq, chain);
        if (plain_col(w->b)) chain = derive_equal(sc, own, w, w->b, w->a, eq, neq, chain);
    }
    sc->derived = chain;
}

/* ---- the outermost table ---- */

/* A copy of w, a term on source s alone, as a scan of that table by itself
 * numbers its columns. */
Expr *access_rebased(Arena *a, const Expr *w, const Source *s) {
    if (!w) return NULL;
    Expr *e = arena_alloc(a, sizeof *e);
    *e = *w;
    if (e->cache) e->cache = &e->cache_store;
    if (e->kind == EX_COLUMN && e->depth == 0) {
        e->col -= s->base;
        if (e->col == s->t->ncols) e->col = -1;
    }
    if (e->kind == EX_FTS_AUX) {
        e->col -= s->base;   /* (where the table's columns start) */
        e->fts_join = false; /* (a row of its own ends with them) */
    }
    e->a = access_rebased(a, w->a, s);
    e->b = access_rebased(a, w->b, s);
    e->c = access_rebased(a, w->c, s);
    if (w->nargs) {
        e->args = arena_alloc(a, sizeof(Expr *) * (size_t)w->nargs);
        for (int i = 0; i < w->nargs; i++) e->args[i] = access_rebased(a, w->args[i], s);
    }
    return e;
}

/* A term an index of source s may find rows by, though the source is small:
 * also IN (SELECT …), which a scan of one table looks up by its result. */
static bool finds(const SourceList *sl, const Expr *w) {
    Expr *const *at = const_term(w);
    if (!at && w->kind == EX_IN && w->sub && !w->negated && !w->coll && !w->rown && plain_col(w->a)) at = &w->a;
    return at && can_look_up(sl, *at);
}

/* `t MATCH constant` on source k, an fts5 table. */
static bool match_term(const SourceList *sl, int k, const Expr *w) {
    return w->kind == EX_MATCH && w->fts && w->b && expr_fixed(w->b) && w->a && access_src_of_col(sl, w->a->col) == k;
}

bool access_alone_term(const SourceList *sl, int k, const Expr *w) {
    if (w->kind == EX_IN && w->sub && !w->rown) return narrow_sub_fixed(w->sub) && access_local_to(sl, k, w->a);
    return access_local_to(sl, k, w);
}

static bool own_term(const SourceList *sl, int k, const Expr *w) { return !w->konst && (match_term(sl, k, w) || access_alone_term(sl, k, w)); }

/* … those with a subquery, or the others, joined to own by AND. */
static Expr *own_terms(const Scan *sc, int k, bool subs, Expr *own) {
    const struct JoinTerms *jt = sc->terms;
    Arena *a = sc->ctx->arena;
    for (int i = 0; jt && i < jt->n; i++) {
        const Expr *w = jt->w[i];
        if (sc->fills[jt->from[i]] || (w->sub != NULL) != subs || !own_term(sc->sl, k, w)) continue;
        own = and_also(a, own, access_rebased(a, w, &sc->sl->src[k]));
    }
    return own;
}

/* (a subquery runs only for rows that pass the others) */
const Expr *access_own_terms(const Scan *sc, int k) { return own_terms(sc, k, true, own_terms(sc, k, false, NULL)); }
const Expr *access_own_plain(const Scan *sc, int k) { return own_terms(sc, k, false, NULL); }

/* A scan of source k's table by itself, not started. */
Scan *access_alone(Scan *sc, int k) {
    Arena *a = sc->ctx->arena;
    Source *src = arena_alloc(a, sizeof *src);
    *src = sc->sl->src[k];
    src->base = 0;
    SourceList *one = arena_alloc(a, sizeof *one);
    *one = (SourceList){.src = src, .n = 1, .width = src->t->ncols + 1};
    EvalCtx *ctx = arena_alloc(a, sizeof *ctx); /* (its rows are not the join's) */
    *ctx = *sc->ctx;
    Scan *o = arena_alloc(a, sizeof *o);
    scan_init(o, one, &sc->items[k], ctx);
    return o;
}

/* The terms on source k alone that a scan of its table is to test, joined to
 * own by AND. big: all of them (on the copies of the columns), not only those
 * an index may find rows by. sets: those that look into what a subquery gives
 * and find no rows, else the others. */
static Expr *outer_terms(Scan *sc, int k, bool big, bool sets, Expr *own) {
    const SourceList *sl = sc->sl;
    const struct JoinTerms *jt = sc->terms;
    for (int i = 0; i < jt->n + jt->nmore; i++) {
        const bool more = i >= jt->n;
        const Expr *w = more ? jt->more[i - jt->n] : jt->w[i];
        if ((!more && sc->fills[jt->from[i]]) || !own_term(sl, k, w)) continue;
        const bool found = finds(sl, w) || match_term(sl, k, w);
        if ((!big && !found) || (w->kind == EX_IN && w->sub && !found) != sets) continue;
        own = and_also(sc->ctx->arena, own, access_rebased(sc->ctx->arena, w, &sl->src[k]));
        sc->by_outer |= 1u << (more ? jt->of[i - jt->n] : i);
    }
    return own;
}

/* Are there terms on source k that look into what a subquery gives? */
static bool in_sets(const Scan *sc, int k) {
    const struct JoinTerms *jt = sc->terms;
    for (int i = 0; i < jt->n + jt->nmore; i++) {
        const Expr *w = i >= jt->n ? jt->more[i - jt->n] : jt->w[i];
        if (w->kind == EX_IN && w->sub && own_term(sc->sl, k, w)) return true;
    }
    return false;
}

void access_plan_outer(Scan *sc) {
    enum { FEW = 1024 }; /* (so many are looked up in a set one by one, if the join still has them then) */
    const int k = sc->ord ? sc->ord[0] : 0;
    const Source *s = &sc->sl->src[k];
    const Table *t = s->t;
    sc->outer = NULL;
    sc->keyed = NULL;
    sc->by_outer = 0;
    if (!sc->terms || sc->rj || s->lateral || t->stream || t->gen || t->rows.len < 2) return;
    const bool big = t->rows.len >= BIG_ROWS && colcache_on();
    Expr *own = outer_terms(sc, k, big, false, NULL);
    if (big && in_sets(sc, k) && (!own || own_passing(sc, t, own) * (double)t->rows.len > FEW)) own = outer_terms(sc, k, big, true, own);
    Scan *o = access_alone(sc, k);
    o->may_stop = sc->may_stop;
    o->enough = sc->enough * 8; /* (some that no other table joins) */
    if (own) scan_narrow(o, own);
    if (!o->narrowed && !o->failed && big) {
        Expr *keys = key_filters(sc, k, own);
        Scan *f = keys ? access_alone(sc, k) : NULL;
        if (f) {
            f->may_stop = sc->may_stop;
            f->enough = o->enough;
            scan_narrow(f, and_also(sc->ctx->arena, own, keys));
            if (f->ix) scan_by_rowid(f); /* (as if all had been read) */
            if (!f->narrowed) scan_cc_now(f, t);
            if (!f->failed && (f->narrowed || scan_cc_any(f))) {
                sc->outer = f;
                sc->own = own;
                sc->keyed = keys;
                return;
            }
        }
    }
    if (!own) return;
    if (!o->narrowed) scan_cc_now(o, t);
    if (o->failed) sc->failed = true;
    else if (o->narrowed || scan_cc_any(o)) sc->outer = o;
    sc->own = own;
}

/* ---- LEFT JOINs that are none ---- */

/* Is e NULL whenever source k's columns are? */
static bool null_with(const SourceList *sl, int k, const Expr *e) {
    if (!e) return false;
    switch (e->kind) {
    case EX_COLUMN: return access_level_col(sl, k, e) >= 0;
    case EX_CAST: case EX_COLLATE: return null_with(sl, k, e->a);
    case EX_UNARY: return null_with(sl, k, e->a);
    case EX_BINARY:
        if (e->op == OP_IS || e->op == OP_ISNOT || e->op == OP_AND || e->op == OP_OR || e->op == OP_PTR || e->op == OP_PTR2) return false;
        return null_with(sl, k, e->a) || null_with(sl, k, e->b);
    default: return false;
    }
}

/* Is e a column of a table function? (SQLite: of a virtual table, which might compare in its own way.) */
static bool of_function(const Scan *sc, const Expr *e) {
    const int k = e && e->kind == EX_COLUMN && !e->depth ? access_src_of_col(sc->sl, e->col) : -1;
    return k >= 0 && sc->items[k].is_func;
}

/* Does the condition fail for a row of NULLs of source k? */
static bool rejects_nulls(const Scan *sc, int k, const Expr *w) {
    const SourceList *sl = sc->sl;
    if (!w) return false;
    if (w->kind == EX_BINARY && w->op == OP_AND) return rejects_nulls(sc, k, w->a) || rejects_nulls(sc, k, w->b);
    if (w->kind == EX_BINARY && w->op == OP_OR) return rejects_nulls(sc, k, w->a) && rejects_nulls(sc, k, w->b);
    if (w->kind == EX_BINARY && w->op >= OP_EQ && w->op <= OP_GE && w->op != OP_IS && w->op != OP_ISNOT && (of_function(sc, w->a) || of_function(sc, w->b))) return false;
    if (w->kind == EX_BINARY && w->op == OP_ISNOT && w->b->kind == EX_LITERAL && w->b->lit.type == VT_NULL) return null_with(sl, k, w->a);
    if (w->kind == EX_BETWEEN && !w->rown) return null_with(sl, k, w->a);
    if (w->kind == EX_IN && !w->rown) return w->nargs > 0 && !w->sub && null_with(sl, k, w->a); /* (NOT IN of nothing is true) */
    return null_with(sl, k, w);
}

/* … as SQLite sees it (right: w is on the right of an AND, or a part of
 * something else): x IS NOT NULL counts only where it is all of the
 * conditions or on the left of an AND, and inside an OR both sides of an AND
 * have to fail. */
static bool drops_nulls(const Scan *sc, int k, const Expr *w, bool right, bool inside) {
    if (!w) return false;
    if (w->kind == EX_BINARY && (w->op == OP_AND || w->op == OP_OR)) {
        if (w->op == OP_OR || inside) return drops_nulls(sc, k, w->a, true, true) && drops_nulls(sc, k, w->b, true, true);
        return drops_nulls(sc, k, w->a, false, false) || drops_nulls(sc, k, w->b, true, false);
    }
    return !(right && w->kind == EX_BINARY && w->op == OP_ISNOT) && rejects_nulls(sc, k, w);
}

/* A FULL JOIN is a LEFT JOIN and a RIGHT JOIN an inner join if WHERE drops
 * the rows whose items before it are all NULL: then conditions may be
 * checked, and tables ordered, as in any join. */
void access_drop_right(Scan *sc, const Expr *where) {
    for (int k = 0; k + 1 < sc->sl->n && sc->rj; k++) sc->rj = !rejects_nulls(sc, k, where);
}

/* A LEFT JOIN whose rows of NULLs WHERE or the ON of an inner join drops
 * is an inner join: its table may be looped over first, too. */
void access_drop_fills(Scan *sc, const Expr *where) {
    const int n = sc->dropped ? 0 : sc->sl->n;
    bool small = true; /* (then the order of the rows is SQLite's) */
    for (int k = 0; k < n; k++) small = small && sc->sl->src[k].t->rows.len <= 4096;
    sc->dropped = true;
    for (int k = 1; k < n; k++) {
        if (!sc->fills[k]) continue;
        bool drops = small ? drops_nulls(sc, k, where, false, false) : rejects_nulls(sc, k, where);
        for (int j = 1; j < n && !drops; j++) drops = !sc->fills[j] && (small ? drops_nulls(sc, k, sc->items[j].on, true, false) : rejects_nulls(sc, k, sc->items[j].on));
        if (drops) sc->fills[k] = false;
    }
}

bool access_reorders(const Scan *sc) {
    for (int k = 0; k < sc->sl->n; k++) {
        if (sc->sl->src[k].lateral) return false; /* it reads the items before it */
    }
    return !sc->rj;
}

const Expr *access_cond(const Scan *sc, const Expr *where, int k, int j) {
    if (j == 0) return sc->fills[k] || sc->rj ? NULL : where;
    if (j == k) return sc->items[k].on;
    return sc->fills[k] || sc->fills[j] || sc->rj ? NULL : sc->items[j].on;
}

/* Another table leads than SQLite's loops begin with (lead.c): the rows of
 * the others come as those loops have them all the same. */
void access_order_as(Scan *sc, const Scan *was) {
    const int first = was->ord ? was->ord[0] : 0;
    sc->autos = was->autos;
    sc->by_key = was->by_key;
    sc->backs = was->backs;
    if (!was->walk || sc->sl->src[first].t->rows.len >= LARGE_TABLE_ROWS) return;
    sc->by_key = arena_alloc(sc->ctx->arena, sizeof *sc->by_key * (size_t)sc->sl->n);
    for (int k = 0; was->by_key && k < sc->sl->n; k++) sc->by_key[k] = was->by_key[k];
    sc->by_key[first] = was->walk;
    if (was->walk_back) sc->backs |= 1u << first;
}
