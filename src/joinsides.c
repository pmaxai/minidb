/* An OR whose sides all find rows by an index or the rowid (SQLite's
 * MULTI-INDEX OR), as one more way to go through a table (joincost.c), and
 * the rows of a small table in the order that gives: those of the first
 * side as a query for that side alone would read them, then those of the
 * next one that are not among them, and so on. */
#include "joincost_int.h"
#include "select_int.h"

#include <string.h>

static bool is(const Expr *e, OpKind op) { return e->kind == EX_BINARY && e->op == op; }

void jc_cost_add(Costs *c, uint32_t need, int run, int out) {
    enum { MOST_WAYS = sizeof c->a / sizeof *c->a };
    struct Cost *x = NULL;
    for (int i = 0; i < c->n && !x; i++) {
        struct Cost *o = &c->a[i];
        if (run <= o->run && (need & o->need) == need) x = o;
        else if (o->run <= run && (o->need & need) == o->need) return;
    }
    if (!x && c->n < MOST_WAYS) {
        x = &c->a[c->n++];
        x->out = out;
    } else if (!x) {
        x = c->a;
        for (int i = 1; i < c->n; i++) {
            if (x->run > c->a[i].run) x = &c->a[i];
        }
        if (x->run <= run) return;
    }
    x->need = need;
    x->run = run;
    if (x->out > out) x->out = out;
}

/* The query of table s for the side w of p's condition number `of`: the
 * conditions beside the OR find rows for it, too. */
static Plan *side_plan(const Plan *p, int s, int of, const Expr *w, Costs *costs) {
    Plan *q = arena_alloc(p->sc->ctx->arena, sizeof *q);
    q->sc = p->sc;
    q->n = p->n;
    memcpy(q->rows, p->rows, sizeof q->rows);
    q->side = costs;
    q->where = w;
    q->fixed = p->fixed;
    jc_add_terms(q, w, p->t[of].outer, false);
    jc_more_terms(q);
    for (int i = 0; i < p->nt && q->nt < TERMS; i++) {
        if (i == of) continue;
        q->t[q->nt] = p->t[i];
        q->t[q->nt++].derived = true;
    }
    jc_source_loops(q, s);
    return q;
}

/* What the sides of w, part of p's condition number `of`, cost together
 * (first: none so far); false: one of them finds no rows. */
static bool all_sides(const Plan *p, int s, int of, const Expr *w, Costs *sum, bool *first) {
    if (is(w, OP_OR)) return all_sides(p, s, of, w->a, sum, first) && all_sides(p, s, of, w->b, sum, first);
    Costs own = {0}, was = *sum;
    side_plan(p, s, of, w, &own);
    if (!own.n) return false;
    if (*first) *sum = own;
    else *sum = (Costs){0};
    for (int i = 0; i < was.n && !*first; i++) {
        for (int j = 0; j < own.n; j++) jc_cost_add(sum, was.a[i].need | own.a[j].need, jc_sum(was.a[i].run, own.a[j].run), jc_sum(was.a[i].out, own.a[j].out));
    }
    *first = false;
    return true;
}

void jc_side_loops(Plan *p, int s) {
    const Table *t = p->sc->sl->src[s].t;
    if (p->raw || t->fts || t->auto_index || (p->n == 1 && t->rows.len > 4096)) return; /* (larger ones come in whatever order is fast) */
    for (int i = 0; i < p->nt; i++) {
        const Term *x = &p->t[i];
        Costs sum = {0};
        bool first = true;
        if (x->derived || !is(x->w, OP_OR) || !jc_for_source(p, x, s) || !all_sides(p, s, i, x->w, &sum, &first)) continue;
        for (int j = 0; j < sum.n; j++) jc_add_loop(p, (Loop){.src = s, .need = sum.a[j].need, .terms = 1ull << i, .run = sum.a[j].run + 1, .out = sum.a[j].out, .order = BY_SIDES, .sides = x->w});
    }
}

/* Is w a comparison of another table's column with one of source s on its
 * right? SQLite sees it turned around, as a condition after all others. */
static bool turned(const SourceList *sl, int s, const Expr *w) {
    return w->kind == EX_BINARY && (w->op == OP_EQ || w->op == OP_IS || (w->op >= OP_LT && w->op <= OP_GE)) && !w->rown &&
           w->a->kind == EX_COLUMN && w->b->kind == EX_COLUMN && access_level_col(sl, s, w->a) < 0 && access_level_col(sl, s, w->b) >= 0;
}

/* The sides of w in the order SQLite takes them for source s: first is as
 * they stand, those that it turned around from the last one on. More than
 * MOST_SIDES: 0. */
enum { MOST_SIDES = 32 };

static int list_sides(const Expr *w, const Expr **at, int n) {
    if (is(w, OP_OR)) return list_sides(w->b, at, list_sides(w->a, at, n));
    if (n < MOST_SIDES) at[n] = w;
    return n + 1;
}

static int sides_in_order(const SourceList *sl, int s, const Expr *w, const Expr **at) {
    const Expr *all[MOST_SIDES];
    const int n = list_sides(w, all, 0);
    int m = 0;
    if (n > MOST_SIDES) return 0;
    for (int i = 0; i < n; i++) {
        if (!turned(sl, s, all[i])) at[m++] = all[i];
    }
    for (int i = n; i--;) {
        if (turned(sl, s, all[i])) at[m++] = all[i];
    }
    return m;
}

const OrOrder *jc_side_order(const Plan *p, const Loop *l, uint32_t placed) {
    const Expr *side[MOST_SIDES];
    const int n = sides_in_order(p->sc->sl, l->src, l->sides, side);
    OrOrder *o = arena_alloc(p->sc->ctx->arena, sizeof *o + (size_t)n * sizeof *o->at);
    o->sides = l->sides;
    for (o->n = 0; o->n < n; o->n++) {
        const Plan *q = side_plan(p, l->src, __builtin_ctzll(l->terms), side[o->n], NULL);
        const Loop *best = NULL;
        for (int i = 0; i < q->nl; i++) {
            const Loop *x = &q->l[i];
            if (x->autos || (x->need & ~placed)) continue;
            if (!best || x->run < best->run || (x->run == best->run && x->out < best->out)) best = x;
        }
        if (!best || best->order == BY_SIDES) return NULL;
        o->at[o->n].w = side[o->n];
        o->at[o->n].key = best->order == BY_INDEX ? best->key : NULL;
    }
    return n ? o : NULL;
}

/* ---- the rows ---- */

typedef struct Sides {
    Scan *sc;
    const Select *s;
    const Expr *rest; /* WHERE's other terms (NULL: none) */
    bool *seen;       /* per row of the table */
    uint32_t *pos;
    size_t n;
    int nshown;
    StrBuf how;       /* EXPLAIN: what finds the first of them */
} Sides;

enum { SHOWN = 4 };

static Expr *both(Arena *a, const Expr *l, const Expr *r) {
    if (!l || !r) return (Expr *)(l ? l : r);
    Expr *e = arena_alloc(a, sizeof *e);
    *e = (Expr){.kind = EX_BINARY, .op = OP_AND, .a = (Expr *)l, .b = (Expr *)r, .off = l->off, .end = r->end};
    return e;
}

const Expr *where_without(Arena *a, const Expr *w, const Expr *sides) {
    if (w == sides || w->factored) return NULL;
    if (!is(w, OP_AND)) return w;
    return both(a, where_without(a, w->a, sides), where_without(a, w->b, sides));
}

static bool add_side(Sides *d, const Expr *w) {
    Arena *a = d->sc->ctx->arena;
    EvalCtx ctx = *d->sc->ctx;
    DbError scratch = {0};
    Select *q = arena_alloc(a, sizeof *q);
    *q = *d->s;
    q->from = (FromItem *)d->sc->items;
    q->nfrom = 1;
    q->where = both(a, w, d->rest);
    q->order = NULL;
    q->group = NULL;
    q->having = q->limit = q->offset = NULL;
    q->norder = q->ngroup = 0;
    q->distinct = q->correlated = false;
    q->plan = NULL;
    q->order_ref = NULL;
    ctx.sel = q;
    ctx.err = &scratch;
    Db *db = ctx.db;
    __typeof__(db->plan) plan = db->plan;
    __typeof__(*db->plan) lines = {0}; /* (EXPLAIN has a line for all of it) */
    if (plan) db->plan = &lines;
    Scan one;
    scan_init(&one, d->sc->sl, d->sc->items, &ctx);
    scan_narrow(&one, q->where);
    scan_covering(&one, q);
    db->plan = plan;
    const char *by = lines.len ? strstr(lines.items[0], " USING ") : NULL;
    if (plan && ++d->nshown <= SHOWN) sb_printf(&d->how, "%s%s", d->nshown > 1 ? ", " : "", by ? by + strlen(" USING ") : "SCAN");
    vec_free(&lines);
    bool ok = !one.failed;
    while (ok && scan_next(&one, &ok)) {
        bool keep = true;
        if (!one.exact) ok = where_ok(&ctx, q->where, &keep);
        if (!ok || !keep || d->seen[one.cur]) continue;
        d->seen[one.cur] = true;
        d->pos[d->n++] = (uint32_t)one.cur;
    }
    return ok;
}

bool scan_by_sides(Scan *sc, const Select *s, const Expr *sides, const Expr *rest) {
    Arena *a = sc->ctx->arena;
    const size_t n = sc->sl->src[0].t->rows.len;
    Sides d = {.sc = sc, .s = s, .rest = rest, .seen = arena_alloc(a, n + 1), .pos = arena_alloc_raw(a, sizeof *d.pos * (n + 1))};
    Db *db = sc->ctx->db;
    const Expr *side[MOST_SIDES];
    const int nsides = sides_in_order(sc->sl, 0, sides, side);
    bool ok = nsides > 0;
    for (int i = 0; i < nsides && ok; i++) ok = add_side(&d, side[i]);
    if (ok && db->plan) {
        if (sc->note_at < db->plan->len) {
            db->plan->len--;
            memmove(db->plan->items + sc->note_at, db->plan->items + sc->note_at + 1, sizeof *db->plan->items * (db->plan->len - sc->note_at));
        }
        plan_note(db, "SEARCH %s USING MULTI-INDEX OR (%s%s)", sc->sl->src[0].name, sb_cstr(&d.how), d.nshown > SHOWN ? ", …" : "");
        sc->note_at = SIZE_MAX;
    }
    sb_free(&d.how);
    if (!ok) return false; /* (whoever tests WHERE reports the error) */
    sc->ix = d.pos;
    sc->ix_n = d.n;
    sc->ix_key = NULL;
    sc->ix_neq = 0;
    sc->xp = NULL;
    sc->next = 0;
    sc->narrowed = sc->exact = true;
    return true;
}

void join_by_sides(Scan *sc, int k, const Select *s) {
    const SourceList *sl = sc->sl;
    Arena *a = sc->ctx->arena;
    const Table *t = sl->src[k].t;
    if (sc->rj || t->rows.len < 2 || t->stream || t->gen || sl->src[k].lateral || !access_local_to(sl, k, sc->sides)) return;
    const Expr *w, *rest = NULL;
    int from;
    for (int i = 0; access_term(sc, i, &w, &from); i++) {
        if (w != sc->sides && !w->factored && !sc->fills[from] && access_local_to(sl, k, w)) rest = both(a, rest, access_rebased(a, w, &sl->src[k]));
    }
    Scan *one = access_alone(sc, k);
    if (!scan_by_sides(one, s, access_rebased(a, sc->sides, &sl->src[k]), rest)) return;
    sc->outer = one;
    sc->by_outer = 0; /* (what follows from other conditions is not among rest) */
}
