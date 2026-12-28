/* Loop order and estimated rows of joins, as SQLite's planner sees them
 * without statistics (access_plan_order in exec_int.h): every way to loop over a table with its
 * setup cost, cost per start and rows, then the cheapest order of the
 * tables, sorting for GROUP BY, DISTINCT or ORDER BY included. Costs and
 * rows are logarithms, 10 * log2(x) in integers ("L"): ties fall as there. */
#include "aggregate.h"
#include "joincost_int.h"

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
    } else if (w->any && !w->group && rows > 10) {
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

static void want(Plan *p, const Expr *e, bool desc, const Select *q) {
    Wanted *w = &p->want;
    if (e->kind == EX_LITERAL && e->lit.type == VT_INT && !e->bound && !e->truefalse && e->lit.u.i > 0 && e->lit.u.i <= q->ncols) {
        for (int i = 0; i < q->ncols; i++) {
            if (q->cols[i].e->kind == EX_STAR) return; /* (its number is another then) */
        }
        e = q->cols[e->lit.u.i - 1].e;
    }
    if (e->konst) return;
    if (w->n == WANTED) {
        w->cut = true;
        return;
    }
    w->desc[w->n] = desc;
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
            want(p, e, false, q);
        }
    }
}

static void find_wanted(Plan *p) {
    const Select *q = p->sc->ctx->sel;
    Wanted *w = &p->want;
    w->limit = -1;
    if (!q || q->from != p->sc->items) return;
    if (q->ngroup) {
        w->any = w->group = true;
        for (int i = 0; i < q->ngroup; i++) {
            const int at = w->n;
            want(p, q->group[i], false, q);
            if (w->n > at) w->term[at] = i;
        }
        return;
    }
    for (int i = 0; i < q->ncols; i++) {
        if (agg_find(q->cols[i].e)) return; /* one row */
    }
    if (q->norder) {
        for (int i = 0; i < q->norder; i++) want(p, order_term(q, i), q->order[i].desc, q);
    } else if (q->distinct && !never_alike(p, q)) {
        w->any = true;
        for (int i = 0; i < q->ncols; i++) {
            if (q->cols[i].e->kind != EX_STAR) want(p, q->cols[i].e, false, q);
            else want_all(p, q);
        }
    }
    if (q->limit && q->limit->kind == EX_LITERAL && q->limit->lit.type == VT_INT && q->limit->lit.u.i >= 0) w->limit = jc_l((uint64_t)q->limit->lit.u.i);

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
    p->want.any = p->want.group = p->want.cut = p->raw = false;
    p->side = NULL;
    p->own = p->n > 1 && own_order_free(sc);
    for (int k = 0; k < p->n; k++) {
        const Table *t = sc->sl->src[k].t;
        p->rows[k] = t->auto_index && t->expected ? t->expected - ZERO : N_ROWS;
    }
    p->fixed.n = 0;
    p->fixed.blob = false;
    if (p->n > 1) {
        jc_find_fixed(p, where);
        for (int j = 1; j < p->n; j++) jc_find_fixed(p, sc->fills[j] ? NULL : sc->items[j].on);
    }
    jc_add_terms(p, jc_parsed(sc->ctx->arena, where), 0, false); /* (0 OR a = 1 fixes no column, yet) */
    for (int j = 1; j < p->n; j++) jc_add_terms(p, jc_parsed(sc->ctx->arena, sc->items[j].on), sc->fills[j] ? j : 0, false);
    jc_add_terms(p, sc->derived, 0, true);
    jc_more_terms(p);
    find_wanted(p);
    for (int k = 0; k < p->n; k++) jc_source_loops(p, k);
    for (int i = 0; sc->first && i < p->nl; i++) { /* (that one before all others) */
        if (p->l[i].src != sc->first - 1) p->l[i].need |= 1u << (sc->first - 1);
    }
}

/* The best order for the rows alone, then with the cost of sorting them. */
static bool plan_best(Plan *p, Path *best) {
    const Select *q = p->sc->ctx->sel;
    const int again = q && q->correlated ? 48 : 0;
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
    const Select *q = p->sc->ctx->sel;
    if (!p->want.group || !p->want.n || p->want.cut || best->sorted != p->want.n) return NULL;
    GroupOrder *g = arena_alloc(a, sizeof *g);
    g->term = arena_alloc(a, sizeof *g->term * (size_t)q->ngroup);
    g->desc = arena_alloc(a, sizeof *g->desc * (size_t)q->ngroup);
    uint32_t back;
    sorted_by(p, best->loop, p->n, 0, false, &back, g);
    for (int i = 0; i < q->ngroup; i++) { /* (one value, or one for each group so far) */
        bool there = false;
        for (int j = 0; j < g->n; j++) there |= g->term[j] == i;
        if (!there) g->term[g->n++] = i;
    }
    for (int i = 0; i < g->n; i++) g->odd |= g->term[i] != i || g->desc[i];
    return g;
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
    sc->by_rowids = false;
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
    sc->by_rowids = p->l[best.loop[0]].order == BY_ROWID && !(best.turned & 1);
    sc->autos = arena_alloc(a, sizeof *sc->autos * (size_t)n);
    const Loop *first = &p->l[best.loop[0]];
    if (first->order == BY_INDEX && !first->finds && (!first->ranges || but_nulls(p, first))) {
        sc->walk = first->key;
    }
    sc->walk_back = first->order == BY_INDEX && (best.turned & 1) && !p->want.any; /* (not for DISTINCT, SQLite) */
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
        if (!own && L && (best.turned >> L & 1) && !p->want.any && sl->src[l->src].t->rows.len <= 4096) sc->backs |= 1u << l->src;
        if (!own && l->order == BY_INDEX && (L ? !sl->src[l->src].lateral : l->finds || l->ranges) && sl->src[l->src].t->rows.len <= 4096) {
            if (!sc->by_key) sc->by_key = arena_alloc(a, sizeof *sc->by_key * (size_t)n);
            sc->by_key[l->src] = l->key;
        }
    }
    /* ORDER BY that the last loop alone gives: SQLite sorts all the same, but
     * goes through that loop's rows in its direction (equal ones show it) */
    const Loop *last = &p->l[best.loop[n - 1]];
    uint32_t back = 0;
    if (sc->by_key && sc->by_key[last->src] && best.sorted <= 0 && p->want.n && !p->want.any &&
        sorted_by(p, &best.loop[n - 1], 1, placed & ~(1u << last->src), true, &back, NULL) == p->want.n && back) sc->backs |= 1u << last->src;
    if (!moved) return;
    sc->ord = ord;
    sc->lvl = lvl;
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

RowOrder access_row_order(Scan *sc, const Expr *where) {
    static bool none[1];
    const Expr *w = as_written(sc, where);
    RowOrder o = {ROWS_AS_THEY_ARE, NULL, false, false, false, NULL, NULL};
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
        o.back = (best.turned & 1) && !p.want.any;
        /* rows to be sorted that would come sorted for each value of an IN
         * list are read as if they were not to be */
        uint32_t back = 0;
        if (best.sorted <= 0 && p.want.n && !p.want.any && l->order == BY_INDEX && sorted_by(&p, best.loop, 1, 0, true, &back, NULL) == p.want.n) o.back = back & 1;
        o.finds = l->finds || l->ranges;
        o.covers = l->order == BY_INDEX && !o.finds && jc_covered(&sc->sl->src[0], l->key);
        o.groups = group_order(&p, &best, a);
    }
    if (keep) {
        q->plan = arena_alloc(a, sizeof *q->plan);
        q->plan->where = where;
        q->plan->one = o;
    }
    return o;
}

/* GROUP BY gives a hundred rows, aggregates alone one, DISTINCT an eighth
 * of what WHERE lets through; without DISTINCT conditions on one table
 * that find no rows are not counted. */
short access_expected(EvalCtx *ctx, const SourceList *sl, const Select *s, bool grouped) {
    int rows = 0;
    if (s->ngroup) {
        rows = jc_l(100);
    } else if (!grouped && sl->n) {
        rows = N_ROWS;
        Scan sc;
        scan_init(&sc, sl, s->from, ctx);
        if (sl->n > PLANNED || sc.rj || !access_reorders(&sc)) return 0;
        static bool none[1];
        if (sl->n == 1) sc.fills = none;
        else access_terms(&sc, s->where);
        if (sl->n > 1) access_derive(&sc);
        Plan p;
        Path best = {0};
        plan_init(&p, &sc, s->where);
        if (sl->n == 1 && !s->distinct) {
            p.nl = 0;
            p.raw = true;
            jc_source_loops(&p, 0);
        }
        if (!plan_best(&p, &best)) return 0;
        rows = best.rows < MOST ? best.rows : MOST;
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
