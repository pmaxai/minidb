/* Joins of tables that are still in the file with ORDER BY … LIMIT by a
 * column of one of them: the first rows of that table in this order lead,
 * the others are looked up for them (cold_join.c); eight times as many while
 * too few come through. All rows that are equal in the column to the last
 * one are read, too, so what comes through is what comes first. */
#include "cold.h"
#include "select_int.h"

enum { MOST = 1000 }; /* rows wanted */

/* The source that leads for the first ORDER BY term, *col its column;
 * -1: none can. */
static int leader(const Select *s, const SourceList *sl, const ResultCol *rcs, const int *ref, const EvalCtx *ctx, int64_t most, int *col) {
    if (sl->n < 2 || !s->norder || ((const Db *)ctx->db)->plan || most < 1 || most > MOST || s->order[0].nulls) return -1;
    const Expr *e = ref[0] >= 0 ? rcs[ref[0]].e : s->order[0].e;
    if (e->kind != EX_COLUMN || e->depth) return -1;
    const int k = access_src_of_col(sl, e->col);
    if (k < 0 || !sl->src[k].t->origin || sl->src[k].t->origin->part || sl->src[k].t->cold_work || (k && s->from[k].join == JOIN_LEFT)) return -1;
    *col = access_level_col(sl, k, e);
    return k;
}

static bool lead_with(Scan *sc, const Select *s, const ResultCol *rcs, const int *ref, int k, int col, int64_t take) {
    if ((uint64_t)take > sc->sl->src[k].t->origin->root_rows / 16) return false;
    sc->lead = 1 + k;
    sc->lead_rows = take;
    sc->order_by = col;
    sc->order_coll = expr_collation(ref[0] >= 0 ? rcs[ref[0]].e : s->order[0].e);
    sc->last_rows = s->order[0].desc;
    return true;
}

int lead_join(Select *s, const ReadySelect *r, EvalCtx *ctx, int64_t most, Collector *c) {
    int col;
    const int k = c->keep || r->embeds ? -1 : leader(s, r->sl, r->rcs, r->ref, ctx, most, &col);
    if (k < 0) return 0;
    for (int64_t take = 4 * most + 32;; take *= 8) {
        Scan sc;
        scan_init(&sc, r->sl, s->from, ctx);
        sc.can_stream = true;
        bool ok = true;
        if (lead_with(&sc, s, r->rcs, r->ref, k, col, take)) scan_narrow(&sc, s->where);
        if (sc.failed) return -1;
        while (sc.lead && ok && scan_next(&sc, &ok)) {
            bool pass = true;
            if (!sc.exact) ok = where_ok(ctx, s->where, &pass);
            if (ok && pass) ok = collect_row(c);
        }
        if (!ok) return -1;
        if (sc.lead && (sc.lead_all || (int64_t)c->rows.len >= most)) return 1;
        collector_free(c); /* too few came through the join */
        collector_init(c, s, r->rcs, r->ncols, r->ref, ctx, most, 0);
        cold_unfill(&sc);
        if (!sc.lead) return 0;
    }
}

/* Outside of aggregates e reads only columns of source k and those that
 * GROUP BY names. */
static bool fixed_by(const Expr *e, const Select *s, const SourceList *sl, int k) {
    if (!e || aggregate_kind(e) != AGG_NONE) return true;
    if (e->kind == EX_STAR || e->sub || e->win) return false;
    if (e->kind == EX_COLUMN && !e->depth && access_src_of_col(sl, e->col) != k) {
        int i = 0;
        while (i < s->ngroup && (s->group[i]->kind != EX_COLUMN || s->group[i]->depth || s->group[i]->col != e->col)) i++;
        return i < s->ngroup;
    }
    if (!fixed_by(e->a, s, sl, k) || !fixed_by(e->b, s, sl, k) || !fixed_by(e->c, s, sl, k)) return false;
    for (int i = 0; i < e->nargs; i++) {
        if (!fixed_by(e->args[i], s, sl, k)) return false;
    }
    return true;
}

bool lead_groups(GroupLead *l, Scan *sc, const Select *s, const ResultCol *rcs, int ncols, const int *ref, int64_t most) {
    const SourceList *sl = sc->sl;
    int col;
    const int k = l->take ? leader(s, sl, rcs, ref, sc->ctx, most, &col) : -1;
    if (k < 0) return false;
    const Table *t = sl->src[k].t;
    bool one = false; /* GROUP BY has k's rowid: a group is of one row of k */
    for (int i = 0; i < s->ngroup && !one; i++) {
        const int c = access_level_col(sl, k, s->group[i]);
        one = c >= 0 && (c == t->ncols || c == t->ipk);
    }
    if (!one || !fixed_by(s->having, s, sl, k)) return false;
    for (int i = 0; i < ncols; i++) {
        if (!fixed_by(rcs[i].e, s, sl, k)) return false;
    }
    for (int i = 0; i < s->norder; i++) {
        if (ref[i] < 0 && !fixed_by(s->order[i].e, s, sl, k)) return false;
    }
    return lead_with(sc, s, rcs, ref, k, col, l->take);
}
