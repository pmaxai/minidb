/* ORDER BY a distance or an fts5 rank LIMIT k over a join: SELECT d.title
 * FROM chunks c JOIN docs d ON d.id = c.doc_id ORDER BY
 * vec_distance_cosine(c.emb, …) LIMIT 10. The nearest (best) rows of that
 * one table are found as in a query of it alone (vector index, int8 copy,
 * postings), some more than k, and only they are joined. If too few come
 * through the join, more of them are taken, up to an eighth of the table;
 * then the join runs as ever. Rows left out come after all rows joined, so
 * k rows from the join are the answer. */
#include "cold.h"
#include "exec_int.h"
#include "fts_match.h"

#include <string.h>

/* The source whose distance or rank e is, or -1; *own: e as a query of
 * that table alone has it. */
static int ranked_source(const Scan *sc, const Expr *e, const Expr **own) {
    const SourceList *sl = sc->sl;
    if (e->kind == EX_FTS_AUX) {
        for (int k = 0; k < sl->n; k++) {
            if (!sl->src[k].t->fts || !fts_by_rank(e, sl->src[k].match)) continue;
            *own = e;
            return k;
        }
        return -1;
    }
    if (e->kind != EX_FUNC || e->nargs != 2) return -1;
    for (int k = 0; k < sl->n; k++) {
        int metric, col;
        const Expr *q;
        if (!access_local_to(sl, k, e)) continue;
        const Expr *r = access_rebased(sc->ctx->arena, e, &sl->src[k]);
        if (!vec_distance_term(r, &sl->src[k], &metric, &col, &q)) return -1;
        *own = r;
        return k;
    }
    return -1;
}

bool same_distance(const Scan *sc, const Expr *x, const Expr *y) {
    if (x == y) return true;
    const Expr *a, *b, *p, *q;
    int m1, m2, c1, c2;
    const int k = ranked_source(sc, x, &a);
    if (k < 0 || ranked_source(sc, y, &b) != k || a->kind != EX_FUNC || b->kind != EX_FUNC) return false;
    const Source *src = &sc->sl->src[k];
    if (!vec_distance_term(a, src, &m1, &c1, &p) || !vec_distance_term(b, src, &m2, &c2, &q) || m1 != m2 || c1 != c2) return false;
    Value u, v;
    if (!eval_expr(sc->ctx, p, &u) || !eval_expr(sc->ctx, q, &v)) return false;
    return u.type == v.type && u.n == v.n && u.type == VT_VECTOR && memcmp(u.u.v, v.u.v, sizeof(float) * u.n) == 0;
}

bool join_topk_plan(JoinTopk *j, Scan *sc, const Expr *e, const OrderTerm *by, int64_t most) {
    const SourceList *sl = sc->sl;
    if (!sl->n || sc->rj || sc->done || most < 1) return false;
    j->src = ranked_source(sc, e, &j->e);
    if (j->src < 0) return false;
    const Table *t = sl->src[j->src].t;
    j->rows = t->origin ? (size_t)t->origin->root_rows : t->rows.len;
    if (t->gen || j->rows < 256 || (uint64_t)most > j->rows / 32) return false;
    j->order = *by;
    j->order.e = (Expr *)j->e;
    j->take = (size_t)most * 4 + 32;
    return true;
}

/* o, a scan of one table not narrowed yet: only its rows that satisfy own
 * and are among the best j->take, ties included (*all: every such row). */
static bool take_best(const JoinTopk *j, Scan *o, const Expr *own, bool *all) {
    const bool rank = j->e->kind == EX_FTS_AUX;
    if (!j->order.desc && j->order.nulls != 2) {
        o->topk_e = j->e;
        o->topk_k = (int64_t)j->take;
    }
    scan_narrow(o, own);
    if (o->failed) return false;
    const Table *t = o->sl->src[0].t;
    const bool best = rank && o->ix && !o->match; /* the postings gave the best of them right away */
    const size_t there = o->ix ? o->ix_n : o->narrowed ? o->end - o->next : t->rows.len;
    OrderTerm by = j->order;
    const Select q = {.where = (Expr *)own, .order = &by, .norder = 1};
    const int ref = -1;
    if (!o->ix && (there <= j->take || (t->origin && o->rows_read))) {
        /* all there are, or the table is still in the file and these are
         * the rows a search of the index there found */
        uint32_t *ix = arena_alloc_raw(o->ctx->arena, sizeof *ix * (there + 1));
        for (size_t i = 0; i < there; i++) ix[i] = (uint32_t)((o->narrowed ? o->next : 0) + i);
        *all = o->rows_read ? there < j->take : true;
        o->ix = ix;
        o->ix_n = there;
        o->next = 0;
        o->narrowed = true;
        return true;
    }
    if (rank ? !own || !scan_rank_topk(o, &q, NULL, &ref, (int64_t)j->take) : !scan_vec_topk(o, &q, NULL, &ref, (int64_t)j->take)) return false;
    if (!o->ix) return false; /* (a NULL distance, a MATCH with other conditions …) */
    *all = best ? there < j->take : there <= j->take;
    if (!*all && !best && o->ix_n == there && there > j->take * 2) return false; /* (nothing was left out) */
    return true;
}

static bool best_joined(JoinTopk *j, Scan *sc, const Select *s, bool *all) {
    const int k = j->src;
    EvalCtx *ctx = sc->ctx;
    Arena *a = ctx->arena;
    if (sc->sl->n == 1) return take_best(j, sc, s->where, all);
    sc->first = k + 1;
    Source *src = &sc->sl->src[k];
    const bool cold = src->t->origin && !src->t->fts; /* (its rows first: those of the others go by them) */
    if (cold) access_terms(sc, s->where);
    else scan_narrow(sc, s->where);
    if (!cold && (sc->failed || (sc->ord ? sc->ord[0] : 0) != k || sc->fills[k] || src->t->stream || src->t->rows.len < 256)) return false;
    Source *one = arena_alloc(a, sizeof *one);
    *one = *src;
    one->base = 0;
    SourceList *list = arena_alloc(a, sizeof *list);
    *list = (SourceList){.src = one, .n = 1, .width = src->t->ncols + 1};
    EvalCtx *oc = arena_alloc(a, sizeof *oc);
    *oc = *ctx;
    Scan *o = arena_alloc(a, sizeof *o);
    scan_init(o, list, &sc->items[k], oc);
    const bool got = take_best(j, o, access_own_terms(sc, k), all);
    src->t = one->t; /* (read as a whole after all) */
    sc->failed = o->failed;
    if (!got) return false;
    if (cold) {
        scan_narrow(sc, s->where);
        if (sc->failed || (sc->ord ? sc->ord[0] : 0) != k || sc->fills[k]) return false;
    }
    sc->outer = o;
    sc->by_outer = 0;
    sc->semi = NULL;
    sc->semi_ix = NULL;
    return true;
}

bool join_topk_round(JoinTopk *j, Scan *sc, const Select *s, bool *all) {
    cold_unfill(sc);
    const bool ok = best_joined(j, sc, s, all);
    if (!ok) cold_unfill(sc);
    return ok;
}
