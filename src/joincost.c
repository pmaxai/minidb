/* Loop order and estimated rows of joins, as SQLite's planner sees them
 * without statistics (access_plan_order in exec_int.h): every way to loop over a table with its
 * setup cost, cost per start and rows, then the cheapest order of the
 * tables, sorting for GROUP BY, DISTINCT or ORDER BY included. Costs and
 * rows are logarithms, 10 * log2(x) in integers ("L"): ties fall as there. */
#include "aggregate.h"
#include "joincost_int.h"

#include <limits.h>
#include <string.h>

short expected_rows(uint64_t n) { return (short)(ZERO + jc_l(n)); }

short expected_sum(short a, short b) { return a && b ? (short)(ZERO + jc_sum(a - ZERO, b - ZERO)) : 0; }

short expected_limit(short e, const Expr *limit) {
    while (limit && limit->kind == EX_UNARY && limit->op == OP_POS) limit = limit->a;
    if (!e || !limit || limit->kind != EX_LITERAL || limit->bound || limit->lit.type != VT_INT || limit->lit.u.i <= 0) return e;
    const short n = expected_rows((uint64_t)limit->lit.u.i);
    return n < e ? n : e;
}

/* ---- the order rows come in ---- */

/* Loop l finds rows by an IN list on column c of its table: its values in
 * turn, not one. */
static bool listed(const Plan *p, const Loop *l, int c) {
    for (int i = 0; i < p->nt; i++) {
        const Handle *h = l->terms >> i & 1 ? jc_handle(&p->t[i], l->src, c) : NULL;
        if (h) return h->how == H_IN;
    }
    return false;
}

/* WHERE lets the wanted term i, a column of source s, have one value only. */
static bool one_value(const Plan *p, int s, int i, uint32_t before) {
    const int c = jc_wanted_column(p, s, i);
    for (int j = 0; j < 2 * p->nt && c >= 0; j++) {
        const Handle *h = &p->t[j / 2].h[j % 2];
        if (h->how == H_EQ && !h->other && h->src == s && h->col == c && !(h->need & ~before) && (h->null || h->coll == expr_collation(p->want.e[i]))) return true;
    }
    return false;
}

/* How many leading wanted terms the loops at[0..n) give in order (-1: all
 * so far, and what later loops add decides); *back: with these of them (a
 * bit each) walked backwards. before: tables that have a row already. each: as far as
 * the rows of one value of an IN list go. */
static int sorted_by(const Plan *p, const unsigned char *at, int n, uint32_t before, bool each, uint32_t *back, GroupOrder *g) {
    const Wanted *w = &p->want;
    const uint32_t all = (1u << w->n) - 1;
    each = each || w->lists;
    uint32_t sat = 0, fixed = 0;
    bool distinct = true; /* no two rows so far alike in the terms so far */
    *back = 0;
    for (int L = 0; L < n && distinct && sat != all; L++) {
        const Loop *l = &p->l[at[L]];
        const Table *t = p->sc->sl->src[l->src].t;
        for (int i = 0; i < w->n; i++) { /* equal to what is fixed by now */
            if (one_value(p, l->src, i, before) || (each && listed(p, l, jc_wanted_column(p, l->src, i)))) sat |= 1u << i;
        }
        if (l->order == BY_NOTHING || l->order == BY_SIDES) return 0;
        if (l->order != BY_ONE_ROW) {
            const int nkey = l->order == BY_INDEX ? l->key->n : 0;
            bool unique = nkey && l->unique, by_rowid = false;
            int turned = -1; /* walked backwards? */
            SortCol cols[SORT_COLS];
            const int ncols = jc_sort_columns(t, nkey ? l->key : NULL, cols);
            unique &= !l->nulls;
            for (int j = 0; j < ncols; j++) {
                const int c = cols[j].col;
                if (l->order == BY_INDEX && j < l->neq && (each || !listed(p, l, c))) continue; /* (one value) */
                if (c < t->ncols && !t->cols[c].not_null) unique = false;
                int hit = -1;
                for (int i = 0; i < w->n && hit < 0; i++) {
                    if (sat >> i & 1) continue;
                    if (jc_wanted_column(p, l->src, i) == c && (c == t->ncols || cols[j].coll == expr_collation(w->e[i]))) hit = i;
                    else if (!w->any) break;
                }
                if (hit >= 0 && !w->group) {
                    const bool back = w->desc[hit] != cols[j].desc;
                    if (turned >= 0 && turned != back) hit = -1;
                    else turned = back;
                }
                if (hit >= 0 && w->ends[hit] && j != l->neq) hit = -1;
                if (hit < 0) {
                    if (j == 0 || j < nkey) unique = false;
                    break;
                }
                sat |= 1u << hit;
                if (g) g->term[g->n] = p->want.term[hit], g->desc[g->n++] = cols[j].desc;
                if (c == t->ncols) by_rowid = true;
            }
            if (turned == 1) *back |= 1u << L;
            distinct = unique || by_rowid;
        }
        before |= 1u << l->src;
        if (!distinct) break;
        fixed |= 1u << l->src;
        for (int i = 0; i < w->n; i++) {
            if (w->reads[i] && !(w->reads[i] & ~fixed)) sat |= 1u << i;
        }
    }
    if (sat == all) return w->n;
    if (distinct) return -1;
    int lead = w->n - 1;
    while (lead > 0 && (~sat & ((1u << lead) - 1))) lead--;
    return lead;
}

static int sort_cost(const Wanted *w, int rows, int sorted) {
    int c = rows + 10;
    if (sorted > 0) c += jc_l((uint64_t)((w->n - sorted) * 100 / w->n)) - 66;
    if (w->limit >= 0) {
        c += sorted ? 16 : 10;
        if (w->limit < rows) rows = w->limit;
    } else if (w->fewer && rows > 10) {
        rows -= 10;
    }
    return c + jc_log(rows);
}

/* ---- the search ---- */

/* Of two ways that cost the same the one by the smaller index is taken. */
static bool narrower(const Loop *a, const Loop *b) { return a->order != BY_ROWID && b->key && a->key && a->width < b->width; }

/* The cheapest order of all tables: the best few partial ones are carried
 * from level to level. rows: L of the result's rows for the cost of
 * sorting it (-1: nothing is to be sorted). */
static bool search(const Plan *p, int rows, int again, Path *best) {
    Path from[KEEP], to[KEEP];
    int nfrom = 1;
    from[0] = (Path){.rows = again, .sorted = rows >= 0 ? -1 : 0};
    const int keep = p->n == 2 ? 5 : KEEP, nwant = rows >= 0 ? p->want.n : 0;
    for (int L = 0; L < p->n; L++) {
        int nto = 0, worst = 0;
        for (int f = 0; f < nfrom; f++) {
            for (int i = 0; i < p->nl; i++) {
                const Loop *l = &p->l[i];
                if ((l->need & ~from[f].placed) || (from[f].placed >> l->src & 1) || (l->autos && from[f].rows < 3)) continue;
                Path x = from[f];
                x.loop[L] = (unsigned char)i;
                x.placed |= 1u << l->src;
                x.unsorted = jc_sum(jc_sum(l->setup, l->run + x.rows), x.unsorted);
                x.rows += l->out;
                if (x.sorted < 0) x.sorted = sorted_by(p, x.loop, L + 1, 0, false, &x.turned, NULL);
                x.cost = x.unsorted;
                if (x.sorted >= 0 && x.sorted < nwant) x.cost = jc_sum(x.unsorted, sort_cost(&p->want, rows, x.sorted)) + 3;
                else x.unsorted -= 2;
                int at = 0;
                while (at < nto && (to[at].placed != x.placed || (to[at].sorted < 0) != (x.sorted < 0))) at++;
                if (at < nto) {
                    const Path *y = &to[at];
                    if (y->cost != x.cost ? y->cost < x.cost : y->rows != x.rows ? y->rows < x.rows : y->unsorted != x.unsorted ? y->unsorted < x.unsorted : !narrower(&p->l[x.loop[L]], &p->l[y->loop[L]])) continue;
                } else if (nto < keep) {
                    nto++;
                } else {
                    if (x.cost > to[worst].cost || (x.cost == to[worst].cost && x.unsorted >= to[worst].unsorted)) continue;
                    at = worst;
                }
                to[at] = x;
                worst = 0;
                for (int j = 1; j < nto; j++) {
                    if (to[j].cost > to[worst].cost || (to[j].cost == to[worst].cost && to[j].unsorted > to[worst].unsorted)) worst = j;
                }
            }
        }
        if (!nto) return false;
        memcpy(from, to, sizeof(Path) * (size_t)nto);
        nfrom = nto;
    }
    *best = from[0];
    for (int f = 1; f < nfrom; f++) {
        if (from[f].cost < best->cost) *best = from[f];
    }
    return true;
}

/* ---- what the query wants sorted ---- */

static void want(Plan *p, const Expr *e, bool desc, bool ends, const Select *q) {
    Wanted *w = &p->want;
    if (e->kind == EX_LITERAL && e->lit.type == VT_INT && !e->bound && !e->truefalse && e->lit.u.i > 0 && e->lit.u.i <= q->ncols) {
        for (int i = 0; i < q->ncols; i++) {
            if (q->cols[i].e->kind == EX_STAR) { /* (its number is another then) */
                w->cut = true;
                return;
            }
        }
        e = q->cols[e->lit.u.i - 1].e;
    }
    if (e->konst) return;
    if (w->n == WANTED) {
        w->cut = true;
        return;
    }
    w->desc[w->n] = desc;
    w->ends[w->n] = ends;
    w->reads[w->n] = access_reads(p->sc->sl, e);
    w->e[w->n++] = e;
}

/* Does DISTINCT change nothing: no two rows of the one table alike in what
 * is selected? (SQLite: the rowid is there, or all columns of a unique index
 * but those that WHERE fixes, none of them possibly NULL.) */
static bool never_alike(const Plan *p, const Select *q) {
    if (p->n != 1) return false;
    const Table *t = p->sc->sl->src[0].t;
    bool star = false;
    for (int i = 0; i < q->ncols; i++) {
        star |= q->cols[i].e->kind == EX_STAR;
        const Expr *e = q->cols[i].e;
        while (e->kind == EX_COLLATE) e = e->a;
        if (jc_column(p->sc->sl, 0, e) == t->ncols) return true;
    }
    if (star && t->ipk >= 0) return true;
    for (size_t x = 0; x < t->keys.len; x++) {
        const TableKey *k = &t->keys.items[x];
        int j = 0;
        for (; j < k->n; j++) {
            const int c = k->cols[j], coll = key_coll(t, k, j);
            bool there = star && coll == t->cols[c].coll;
            for (int i = 0; i < q->ncols && !there; i++) there = jc_column(p->sc->sl, 0, q->cols[i].e) == c && expr_collation(q->cols[i].e) == coll;
            there = there && t->cols[c].not_null;
            for (int i = 0; i < 2 * p->nt && !there; i++) {
                const Handle *h = &p->t[i / 2].h[i % 2];
                there = h->how == H_EQ && !h->null && !h->is && !h->need && h->col == c && h->coll == coll;
            }
            if (!there) break;
        }
        if (j == k->n) return true;
    }
    return false;
}

/* All columns, for SELECT DISTINCT *. */
static void want_all(Plan *p, const Select *q) {
    for (int s = 0; s < p->n; s++) {
        const Source *src = &p->sc->sl->src[s];
        for (int c = 0; c < src->t->ncols; c++) {
            if (src->hidden && src->hidden[c]) continue;
            Expr *e = arena_alloc(p->sc->ctx->arena, sizeof *e);
            *e = (Expr){.kind = EX_COLUMN, .col = src->base + c, .aff = src->t->cols[c].aff, .coll = src->t->cols[c].coll};
            want(p, e, false, false, q);
        }
    }
}

/* SELECT DISTINCT with the same list as ORDER BY, in whatever directions
 * (NULLs at the usual end): groups for SQLite. */
static bool distinct_groups(const Select *q) {
    if (!q->distinct || q->norder != q->nres || !q->res || q->nwin) return false;
    for (int i = 0; i < q->norder; i++) {
        const OrderTerm *o = &q->order[i];
        if (o->nulls == (o->desc ? 1 : 2) || (o->e->kind == EX_COLLATE && q->res[i]->kind != EX_COLLATE) || !expr_alike(order_term(q, i), q->res[i])) return false;
    }
    return true;
}

static void find_wanted(Plan *p) {
    const Select *q = p->sc->ctx->sel;
    Wanted *w = &p->want;
    w->limit = -1;
    if (!q || q->from != p->sc->items) return;
    for (int i = 0; !q->ngroup && i < q->ncols; i++) {
        if (agg_find(q->cols[i].e)) return; /* one row */
    }
    if (q->ngroup || distinct_groups(q)) {
        w->any = true;
        w->group = q->ngroup;
        w->by = q->ngroup ? (const Expr *const *)q->group : q->res;
        w->nby = q->ngroup ? q->ngroup : q->nres;
        for (int i = 0; i < w->nby; i++) {
            const int at = w->n;
            want(p, w->by[i], !w->group && q->order[i].desc, false, q);
            if (w->n > at) w->term[at] = i;
        }
        return;
    }
    w->fewer = q->distinct;
    w->lists = q->of_end;
    if (q->norder) {
        for (int i = 0; i < q->norder; i++) want(p, order_term(q, i), q->order[i].desc, q->order[i].nulls == (q->order[i].desc ? 1 : 2), q);
    } else if (q->distinct && !never_alike(p, q)) {
        w->any = true;
        for (int i = 0; i < q->ncols; i++) {
            if (q->cols[i].e->kind != EX_STAR) want(p, q->cols[i].e, false, false, q);
            else want_all(p, q);
        }
    }
    const Expr *l = q->limit;
    if (l && (l->kind != EX_LITERAL || (l->bound && !l->folded) || l->lit.type != VT_INT || l->lit.u.i < 0)) return; /* (not known before) */
    if (l && q->one_row && l->lit.u.i != 1) return; /* (LIMIT 3 becomes LIMIT 3 <> 0 there) */
    if (q->one_row) w->limit = 0;
    else if (l) w->limit = jc_l((uint64_t)l->lit.u.i);
}

/* ---- the results ---- */

/* Which columns of level k's table SQLite's automatic index would look up:
 * those of all equalities with what is placed before it. */
static bool *auto_columns(Scan *sc, const Plan *p, int k, uint32_t placed) {
    const Table *t = sc->sl->src[k].t;
    bool *cols = arena_alloc(sc->ctx->arena, (size_t)t->ncols + 1);
    bool any = false;
    for (int i = 0; i < p->nt; i++) {
        for (int x = 0; x < 2; x++) {
            const Handle *h = &p->t[i].h[x];
            if (h->autos && h->src == k && !(h->need & ~placed)) any = cols[h->col] = true;
        }
    }
    return any ? cols : NULL;
}

/* What the subqueries read counts, too: the columns an index has to hold,
 * the tables a condition needs. */
static bool bind_subqueries(Scan *sc) {
    if (!bind_unrun(sc->ctx)) sc->failed = true;
    return !sc->failed;
}

/* Each inner join's ON is tested as soon as its tables have a row. That may
 * be after its own table's level: the loops have another order, or it
 * names a table further to the right. */
static void place_ons(Scan *sc) {
    const int n = sc->sl->n;
    if (sc->rj || n > 32) return;
    int *at = arena_alloc(sc->ctx->arena, sizeof(int) * (size_t)n);
    bool late = false;
    for (int j = 1; j < n; j++) {
        if (sc->fills[j]) continue;
        const uint32_t r = access_reads(sc->sl, sc->items[j].on);
        for (int k = 0; k < n; k++) {
            const int level = sc->lvl ? sc->lvl[k] : k;
            if ((r >> k & 1) && level > at[j]) at[j] = level;
        }
        late = late || at[j] > j;
    }
    sc->on_lvl = at;
    if (sc->ord || !late) return;
    sc->ord = arena_alloc(sc->ctx->arena, sizeof(int) * (size_t)n);
    for (int k = 0; k < n; k++) sc->ord[k] = k;
    sc->lvl = sc->ord;
}

static void plan_init(Plan *p, const Scan *sc, const Expr *where) {
    p->sc = sc;
    p->where = where;
    p->n = sc->sl->n;
    p->nt = p->nl = p->want.n = 0;
    p->want.by = NULL;
    p->want.any = p->want.group = p->want.fewer = p->want.lists = p->want.cut = p->raw = false;
    p->side = NULL;
    p->own = p->n > 1 && own_order_free(sc);
    for (int k = 0; k < p->n; k++) {
        const Table *t = sc->sl->src[k].t;
        p->rows[k] = t->auto_index && t->expected && !sc->sl->src[k].again ? t->expected - ZERO : N_ROWS;
    }
    p->fixed.sc = sc;
    p->fixed.n = 0;
    p->fixed.blob = false;
    if (p->n > 1) {
        jc_find_fixed(p, where);
        for (int j = 1; j < p->n; j++) jc_find_fixed(p, sc->fills[j] ? NULL : sc->items[j].on);
    }
    jc_add_terms(p, where, 0, false); /* (0 OR a = 1 fixes no column, yet) */
    for (int j = 1; j < p->n; j++) jc_add_terms(p, sc->items[j].on, sc->fills[j] ? j : 0, false);
    jc_add_terms(p, sc->derived, 0, true);
    jc_more_terms(p);
    find_wanted(p);
    for (int k = 0; k < p->n; k++) jc_source_loops(p, k);
    for (int i = 0; sc->first && i < p->nl; i++) { /* (that one before all others) */
        if (p->l[i].src != sc->first - 1) p->l[i].need |= 1u << (sc->first - 1);
    }
}

static int rows_out(const EvalCtx *ctx, const SourceList *sl, const Select *s, bool raw, bool *by_group);

/* Is the subquery q in e (grouped: … in an aggregate's arguments)? */
static bool holds(const Expr *e, const Select *q, bool grouped) {
    if (!e) return false;
    if (e->sub == q) return !grouped;
    if (e->kind == EX_FUNC && aggregate_kind(e) != AGG_NONE) grouped = false;
    if (holds(e->a, q, grouped) || holds(e->b, q, grouped) || holds(e->c, q, grouped)) return true;
    for (int i = 0; i < e->nargs; i++) {
        if (holds(e->args[i], q, grouped)) return true;
    }
    return false;
}

/* Does it run while s goes through its rows? Not beside groups or totals;
 * *late: only if the rows of a group come one after another (else they are
 * sorted first). */
static bool runs_inside(const Select *s, const Select *q, bool *late) {
    *late = false;
    bool grouped = s->ngroup || s->having;
    for (int i = 0; i < s->ncols; i++) grouped = grouped || agg_find(s->cols[i].e);
    if (!grouped || holds(s->where, q, false)) return true;
    for (int i = 0; i < s->nfrom; i++) {
        if (holds(s->from[i].on, q, false)) return true;
    }
    for (int i = 0; i < s->ngroup; i++) {
        if (holds(s->group[i], q, false)) return true;
    }
    *late = s->ngroup;
    for (int i = 0; i < s->ncols; i++) {
        if (holds(s->cols[i].e, q, true)) return true;
    }
    return holds(s->having, q, true);
}

/* How often the query runs, as SQLite takes it (at most 28 times): the rows
 * of the queries around it. An automatic index has to pay for itself. */
static int runs_of(const EvalCtx *ctx) {
    enum { MOST_RUNS = 48 };
    Select *q = ctx->sel;
    if (!q || !ctx->parent) return q && q->correlated ? MOST_RUNS : 0;
    if (q->loops_out) return q->loops_out - 1;
    int runs = 0;
    bool known = true;
    for (const EvalCtx *o = ctx->parent; o && runs < MOST_RUNS; q = o->sel, o = o->parent) {
        const SourceList *sl = o->scope;
        if (!o->sel || !sl || sl->n != o->sel->nfrom) { /* (a table read alone, ahead of its query: cold_join.c) */
            known = false;
            runs = MOST_RUNS;
            break;
        }
        bool late, by_group = false;
        if (!sl->n || !runs_inside(o->sel, q, &late)) continue;
        const int rows = rows_out(o, sl, o->sel, false, &by_group);
        if (late && !by_group) continue;
        runs += rows == INT_MIN ? MOST_RUNS : rows > 0 ? rows : 0;
    }
    if (runs > MOST_RUNS) runs = MOST_RUNS;
    if (known) ctx->sel->loops_out = (short)(1 + runs);
    return runs;
}

/* The best order for the rows alone, then with the cost of sorting them. */
static bool plan_best(Plan *p, Path *best) {
    const int again = runs_of(p->sc->ctx);
    if (!search(p, -1, again, best)) return false;
    if (!p->want.n) return true;
    const int rows = best->rows < 0 ? 1 : best->rows + 1;
    for (int L = 0; L < p->n && p->l[best->loop[L]].finds; L++) { /* a table found by = is not to be walked for its order */
        for (int i = 0; i < p->nl; i++) {
            Loop *l = &p->l[i];
            if (l->src == p->l[best->loop[L]].src && !l->finds && !l->ranges && !l->autos) l->need = UINT32_MAX;
        }
    }
    return search(p, rows, again, best);
}

/* The order SQLite's groups come in where the rows come sorted by them, or
 * NULL (then a sorter makes them). */
static const GroupOrder *group_order(const Plan *p, const Path *best, Arena *a) {
    if (!p->want.group || !p->want.n || p->want.cut || best->sorted != p->want.n) return NULL;
    GroupOrder *g = arena_alloc(a, sizeof *g);
    g->term = arena_alloc(a, sizeof *g->term * (size_t)p->want.nby);
    g->desc = arena_alloc(a, sizeof *g->desc * (size_t)p->want.nby);
    uint32_t back;
    sorted_by(p, best->loop, p->n, 0, false, &back, g);
    for (int i = 0; i < p->want.nby; i++) { /* (one value, or one for each group so far) */
        bool there = false;
        for (int j = 0; j < g->n; j++) there |= g->term[j] == i;
        if (!there) g->term[g->n++] = i;
    }
    for (int i = 0; i < g->n; i++) g->odd |= g->term[i] != i || g->desc[i];
    return g;
}

/* ORDER BY has the GROUP BY terms in the same order, and the loops give the groups sorted: which of
 * the loops SQLite walks backwards for its directions (a bit each). */
static uint32_t turned_for_groups(Plan *p, const Path *best) {
    const Select *q = p->sc->ctx->sel;
    if (!p->want.n || p->want.cut || best->sorted != p->want.n || q->norder != p->want.nby) return 0;
    for (int i = 0; i < p->want.nby; i++) {
        if (q->order[i].nulls == (q->order[i].desc ? 1 : 2) || !expr_alike(order_term(q, i), p->want.by[i])) return 0;
    }
    const Wanted was = p->want;
    uint32_t back = 0;
    p->want.any = p->want.group = false;
    for (int i = 0; i < p->want.n; i++) p->want.desc[i] = q->order[p->want.term[i]].desc;
    const bool sorted = sorted_by(p, best->loop, p->n, 0, false, &back, NULL) == p->want.n;
    p->want = was;
    return sorted ? back : 0;
}

/* ORDER BY that the last loop alone gives, or GROUP BY with the ORDER BY's
 * directions: SQLite sorts all the same, but goes through that loop's rows
 * in its direction (equal ones show it): is it backwards? before: the tables
 * of the loops before it. */
static bool last_turned(Plan *p, const Path *best, int n, uint32_t before) {
    const Select *q = p->sc->ctx->sel;
    if (best->sorted > 0 || !p->want.n || (p->want.any && !p->want.group)) return false;
    const Wanted was = p->want;
    for (int i = 0; p->want.group && i < p->want.n; i++) p->want.desc[i] = q->norder == q->ngroup && q->order[p->want.term[i]].desc;
    p->want.any = p->want.group = false;
    uint32_t back = 0;
    const bool all = sorted_by(p, &best->loop[n - 1], 1, before, true, &back, NULL) == p->want.n;
    p->want = was;
    return all && back;
}

/* How SQLite goes through all rows where we look them up (l.ours). */
static const Loop *cheapest_scan(const Plan *p, const Loop *l) {
    const Loop *best = l;
    for (int i = 0; i < p->nl; i++) {
        const Loop *o = &p->l[i];
        if (o->src == l->src && !o->autos && !(o->need & ~l->need) && (best == l || o->run < best->run)) best = o;
    }
    return best;
}

/* Does the loop go through all of an index but its NULLs (x IS NOT NULL)? */
static bool but_nulls(const Plan *p, const Loop *l) {
    for (int i = 0; i < p->nt; i++) {
        const Handle *h = l->terms >> i & 1 ? jc_handle(&p->t[i], l->src, l->key->cols[0]) : NULL;
        if (h && !(h->null && h->how == H_ABOVE)) return false;
    }
    return l->ranges;
}

/* WHERE as SQLite plans with it, whose order of rows small tables keep: NOT
 * (a >= 0) finds nothing in an index there. */
static const Expr *as_written(const Scan *sc, const Expr *where) {
    const Select *q = sc->ctx->sel;
    if (!q || !q->where_was || q->where_now != where || q->from != sc->items) return where;
    for (int k = 0; k < sc->sl->n; k++) {
        if (sc->sl->src[k].t->rows.len >= LARGE_TABLE_ROWS) return where;
    }
    return q->where_was;
}

static void plan_order(Scan *sc, const Expr *where) {
    const SourceList *sl = sc->sl;
    const int n = sl->n;
    sc->lvl = sc->ord = NULL;
    sc->autos = NULL;
    sc->by_key = NULL;
    sc->backs = 0;
    sc->groups = NULL;
    sc->by_rowids = sc->loops_asked = false;
    sc->walk = NULL;
    sc->walk_back = false;
    sc->sides = NULL;
    sc->or_order = NULL;
    if (n >= 2 && !bind_subqueries(sc)) return; /* (they say what they read) */
    access_drop_right(sc, where);
    if (access_reorders(sc)) access_drop_fills(sc, where);
    access_terms(sc, where);
    if (access_reorders(sc)) access_derive(sc);
    if (n < 2 || n > PLANNED || sc->rj) return;
    Arena *a = sc->ctx->arena;
    Plan plan, *p = &plan; /* (not in the arena: a subquery is planned in each run) */
    plan_init(p, sc, as_written(sc, where));
    if (!access_reorders(sc)) {
        for (int i = 0; i < p->nl; i++) p->l[i].need |= (1u << p->l[i].src) - 1;
    }
    Path best = {0};
    if (!plan_best(p, &best)) return;
    sc->groups = group_order(p, &best, a);
    sc->loops_asked = p->want.n && !p->want.any && !p->want.group && !p->want.cut && best.sorted == p->want.n;
    sc->by_rowids = p->l[best.loop[0]].order == BY_ROWID && !(best.turned & 1);
    sc->autos = arena_alloc(a, sizeof *sc->autos * (size_t)n);
    const Loop *first = &p->l[best.loop[0]];
    if (first->order == BY_INDEX && !first->finds && (!first->ranges || but_nulls(p, first))) {
        sc->walk = first->key;
    }
    const uint32_t turned = p->want.by ? turned_for_groups(p, &best) : p->want.any ? 0 : best.turned; /* (not for DISTINCT, SQLite) */
    sc->walk_back = first->order == BY_INDEX && (turned & 1);
    uint32_t placed = 0;
    bool moved = false;
    int *ord = arena_alloc(a, sizeof(int) * (size_t)n), *lvl = arena_alloc(a, sizeof(int) * (size_t)n);
    for (int L = 0; L < n; L++) ord[L] = p->l[best.loop[L]].src;
    const bool own = access_reorders(sc) && own_order(sc, ord);
    if (own) {
        sc->walk = NULL;
        sc->walk_back = false;
    } else if (first->order == BY_SIDES && sl->src[first->src].t->rows.len <= 4096) {
        sc->sides = first->sides;
    }
    if (sc->sqlite_ord) {
        sc->sqlite_keys = arena_alloc(a, sizeof *sc->sqlite_keys * (size_t)n);
        for (int L = 1; L < n; L++) {
            const Loop *l = &p->l[best.loop[L]];
            if (l->order == BY_INDEX && l->key && l->key->n > 1) sc->sqlite_keys[L] = l->key;
        }
    }
    for (int L = 0; L < n; L++) {
        const Loop *l = &p->l[best.loop[L]];
        lvl[ord[L]] = L;
        if (L && l->order == BY_SIDES && !own && !sl->src[l->src].lateral && sl->src[l->src].t->rows.len <= 4096) {
            if (!sc->or_order) sc->or_order = arena_alloc(a, sizeof *sc->or_order * (size_t)n);
            sc->or_order[l->src] = jc_side_order(p, l, placed);
        }
        moved = moved || ord[L] != L;
        if (l->autos && !own) sc->autos[l->src] = auto_columns(sc, p, l->src, placed);
        placed |= 1u << l->src;
        if (l->ours) l = cheapest_scan(p, l);
        if (!own && L && (turned >> L & 1) && sl->src[l->src].t->rows.len <= 4096) sc->backs |= 1u << l->src;
        if (!own && l->order == BY_INDEX && (L ? !sl->src[l->src].lateral : l->finds || l->ranges) && sl->src[l->src].t->rows.len <= 4096) {
            if (!sc->by_key) sc->by_key = arena_alloc(a, sizeof *sc->by_key * (size_t)n);
            sc->by_key[l->src] = l->key;
        }
    }
    const int last = p->l[best.loop[n - 1]].src;
    if (sc->by_key && sc->by_key[last] && last_turned(p, &best, n, placed & ~(1u << last))) sc->backs |= 1u << last;
    if (!moved) return;
    sc->ord = ord;
    sc->lvl = lvl;
}

bool access_in_line(EvalCtx *ctx, Select *s, SourceList *sl) {
    FromItem *it = s->from;
    const Table *t = sl->n == 1 ? sl->src[0].t : NULL;
    Db *db = ctx->db;
    if (s->in_line || !t || !s->where || !ctx->parent || it->is_func || db->dry) return true;
    if (!it->kept && !(t->gen && item_same_again(db, it, t, ctx))) return true;
    s->in_line = true;
    if (t->stream || (!t->gen && t->rows.len < 2) || t->rows.len >= LARGE_TABLE_ROWS) return true;
    if (!bind_unrun(ctx)) return false;
    Scan sc;
    scan_init(&sc, sl, it, ctx);
    sc.fills = (bool[1]){false};
    access_terms(&sc, s->where);
    Plan p;
    plan_init(&p, &sc, s->where);
    Path best = {0};
    if (!plan_best(&p, &best) || !p.l[best.loop[0]].autos) return true;
    const bool *keys = auto_columns(&sc, &p, 0, 0);
    bool ok = true; /* (a recursion ends, or SQLite's index would not) */
    while (keys && t->gen && t->rows.len < LARGE_TABLE_ROWS && cte_gen_more(sl->src[0].t, &ok)) {
    }
    if (!ok) return false;
    if (t->gen && t->rows.len >= LARGE_TABLE_ROWS) return true;
    Table *to = keys ? table_in_line(ctx, &sl->src[0], keys) : NULL;
    if (to) it->kept = sl->src[0].t = to;
    return true;
}

/* A subquery that runs again for each outer row keeps the first run's plan:
 * nothing it depends on changes within a statement. */
struct JoinPlan {
    const Expr *where;
    int runs, look; /* so often it was taken; the plan is made again at run `look`: then sets, copies and indexes are there */
    Scan as; /* its plan's fields only */
    RowOrder one; /* one table: how its rows come */
};

static bool has_or(const Expr *w) {
    return w && w->kind == EX_BINARY && (w->op == OP_OR || (w->op == OP_AND && (has_or(w->a) || has_or(w->b))));
}

/* Do the rows of the one table come as ORDER BY has them? (*ends: but the NULLs, which SQLite reads apart) */
static bool as_asked(Plan *p, const Path *best, bool back, bool *ends) {
    *ends = false;
    if (!p->want.n || p->want.cut || p->want.group || (p->want.any && !p->want.by)) return false;
    for (int i = 0; i < p->want.n; i++) *ends = *ends || p->want.ends[i];
    const Wanted was = p->want;
    uint32_t turned;
    p->want.any = p->want.lists = false; /* (lists: that would be the rows of each value alone) */
    const bool sorted = sorted_by(p, best->loop, 1, 0, false, &turned, NULL) == p->want.n && (turned & 1) == back;
    p->want = was;
    return sorted;
}

RowOrder access_row_order(Scan *sc, const Expr *where) {
    static bool none[1];
    const Expr *w = as_written(sc, where);
    RowOrder o = {.how = ROWS_AS_THEY_ARE};
    const Table *t = sc->sl->src[0].t;
    Select *q = sc->ctx->sel;
    if (!t->indexes.len && !t->keys.len && !t->xindexes.len && !(q && q->ngroup) && !has_or(w)) return o;
    if (q && q->plan && q->plan->where == where && q->from == sc->items) return q->plan->one;
    if (!bind_subqueries(sc)) return o;
    const bool keep = q && (q->correlated || q->part_again) && q->from == sc->items;
    Arena *a = keep ? eval_kept(sc->ctx) : sc->ctx->arena;
    sc->fills = none;
    Plan p;
    Path best = {0};
    plan_init(&p, sc, w);
    if (plan_best(&p, &best)) {
        const Loop *l = &p.l[best.loop[0]];
        o.how = l->order == BY_INDEX ? ROWS_BY_INDEX : l->order == BY_ROWID ? ROWS_BY_ROWID : l->order == BY_SIDES ? ROWS_BY_SIDES : ROWS_AS_THEY_ARE;
        o.key = l->key;
        o.sides = l->sides;
        o.back = (p.want.by && !p.want.group ? turned_for_groups(&p, &best) : p.want.any ? 0 : best.turned) & 1; /* (GROUP BY: group.c) */
        /* rows to be sorted that would come sorted for each value of an IN
         * list are read as if they were not to be */
        o.back = o.back || (l->order == BY_INDEX && last_turned(&p, &best, 1, 0));
        o.finds = l->finds || l->ranges;
        o.covers = l->order == BY_INDEX && !o.finds && jc_covered(&sc->sl->src[0], l->key);
        o.groups = group_order(&p, &best, a);
        bool ends;
        o.asked = as_asked(&p, &best, o.back, &ends);
        o.sorted = o.asked && !ends;
    }
    if (keep) {
        q->plan = arena_alloc(a, sizeof *q->plan);
        q->plan->where = where;
        q->plan->one = o;
    }
    return o;
}

/* About how many rows the loops of s over sl give, as SQLite's planner takes
 * it; raw: conditions on one table that find no rows are not counted; INT_MIN:
 * not known. *by_group: those of a group one after another. */
static int rows_out(const EvalCtx *ctx, const SourceList *sl, const Select *s, bool raw, bool *by_group) {
    Scan sc;
    EvalCtx own = *ctx; /* (s may be running: its row stays) */
    scan_init(&sc, sl, s->from, &own);
    if (sl->n > PLANNED || sc.rj || !access_reorders(&sc)) return INT_MIN;
    static bool none[1];
    if (sl->n == 1) sc.fills = none;
    else access_terms(&sc, s->where);
    if (sl->n > 1) access_derive(&sc);
    Plan p;
    Path best = {0};
    plan_init(&p, &sc, s->where);
    if (sl->n == 1 && raw) {
        p.nl = 0;
        p.raw = true;
        jc_source_loops(&p, 0);
    }
    if (!plan_best(&p, &best)) return INT_MIN;
    *by_group = p.want.group && p.want.n && best.sorted == p.want.n;
    return best.rows < MOST ? best.rows : MOST;
}

/* GROUP BY gives a hundred rows, aggregates alone one, DISTINCT an eighth
 * of what WHERE lets through; without DISTINCT conditions on one table
 * that find no rows are not counted. */
short access_expected(EvalCtx *ctx, const SourceList *sl, const Select *s, bool grouped) {
    int rows = 0;
    if (s->ngroup) {
        rows = jc_l(100);
    } else if (!grouped && sl->n) {
        bool by_group;
        rows = rows_out(ctx, sl, s, !s->distinct, &by_group);
        if (rows == INT_MIN) return 0;
    }
    if (s->distinct && !(sl->n && rows <= 1)) rows -= 30;
    return expected_limit((short)(ZERO + rows), s->limit);
}

static void take_plan(Scan *sc, const Scan *from) {
    sc->ord = from->ord;
    sc->sqlite_ord = from->sqlite_ord;
    sc->sqlite_keys = from->sqlite_keys;
    sc->lvl = from->lvl;
    sc->on_lvl = from->on_lvl;
    sc->fills = from->fills;
    sc->walk = from->walk;
    sc->sides = from->sides;
    sc->or_order = from->or_order;
    sc->walk_back = from->walk_back;
    sc->autos = from->autos;
    sc->by_key = from->by_key;
    sc->backs = from->backs;
    sc->groups = from->groups;
    sc->by_rowids = from->by_rowids;
    sc->loops_asked = from->loops_asked;
    sc->terms = from->terms;
    sc->derived = from->derived;
}

void access_plan_order(Scan *sc, const Expr *where) {
    enum { LOOK = 16 };
    Select *q = sc->ctx->sel;
    if (q && q->from != sc->items) q = NULL;
    if (sc->first) q = NULL;
    int look = LOOK;
    if (q && q->plan && q->plan->where == where) {
        if (++q->plan->runs < q->plan->look || sc->sl->n < 2) {
            take_plan(sc, &q->plan->as);
            return;
        }
        look = q->plan->look * LOOK;
    }
    Arena *arena = sc->ctx->arena;
    if (look > LOOK) {
        sc->ctx->arena = eval_kept(sc->ctx);
        bool *fills = arena_alloc(sc->ctx->arena, sizeof *fills * (size_t)sc->sl->n); /* (scan_init's are this run's) */
        memcpy(fills, sc->fills, sizeof *fills * (size_t)sc->sl->n);
        sc->fills = fills;
    }
    plan_order(sc, where);
    if (!sc->failed) place_ons(sc);
    const bool kept = eval_kept(sc->ctx) == sc->ctx->arena;
    sc->ctx->arena = arena;
    if (!q || !(q->correlated || q->part_again) || sc->failed || !kept) return; /* (what it points to has to stay) */
    q->plan = arena_alloc(eval_kept(sc->ctx), sizeof *q->plan);
    q->plan->where = where;
    q->plan->look = look;
    take_plan(&q->plan->as, sc);
}
