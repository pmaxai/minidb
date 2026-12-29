/* The nearest rows of a table that is still in the file, joined with others
 * whose conditions let some of them through:
 *
 *   FROM chunks c JOIN docs d ON d.id = c.doc_id WHERE d.tenant = 5
 *   ORDER BY vec_distance_cosine(c.e, …) LIMIT 10
 *
 * The search in the index of the file (vec_cold.c) tests the conditions on
 * chunks as it goes, and knows more of them with c.doc_id IN (SELECT d.id FROM
 * docs d WHERE d.tenant = 5): else the nearest ones may all fail in the join,
 * and round after round the tables are read whole in the end. So also for a
 * keyword search, c.id IN (SELECT f.rowid FROM f WHERE f MATCH …). The join
 * itself stays as it is.
 * Memory: the statement's arena. */
#include "exec_int.h"

/* e, a term on d's table alone, as one of a query of its own? (No subqueries, nothing of the queries around.) */
static bool alone(const Expr *e) {
    if (!e) return true;
    if (e->sub || e->win || e->agg || e->kind == EX_STAR || e->kind == EX_FTS_AUX || (e->kind == EX_COLUMN && e->depth)) return false;
    if (!alone(e->a) || !alone(e->b) || !alone(e->c)) return false;
    for (int i = 0; i < e->nargs; i++) {
        if (!alone(e->args[i])) return false;
    }
    return true;
}

/* e, a rebased copy, for a query of its own on that table: its columns by
 * their numbers, whatever they were called or were numbered in the join. */
static void by_number(Expr *e) {
    if (!e) return;
    if (e->kind == EX_COLUMN) {
        e->star = e->col < 0 ? -1 : e->col + 1;
        e->star_src = e->star_depth = e->star_out = 0;
        e->table = NULL;
    }
    by_number(e->a);
    by_number(e->b);
    by_number(e->c);
    for (int i = 0; i < e->nargs; i++) by_number(e->args[i]);
}

Expr *select_alone_terms(Scan *sc, int k) {
    Expr *own = (Expr *)access_own_terms(sc, k); /* (a copy) */
    if (!own || !alone(own)) return NULL;
    by_number(own);
    return own;
}

Select *select_alone(Arena *a, const FromItem *item, Expr *own) {
    Select *q = arena_alloc(a, sizeof *q);
    q->from = arena_alloc(a, sizeof *q->from);
    *q->from = *item;
    q->from->join = JOIN_INNER;
    q->from->on = NULL;
    q->from->flat = NULL;
    q->from->comma = q->from->natural = q->from->part = false;
    q->from->nusing = 0;
    q->from->used = NULL;
    q->from->real = true;
    q->nfrom = 1;
    q->where = own;
    return q;
}

static bool whole_number(const Table *t, const Expr *e, int c) { return e->kind == EX_COLUMN && !e->depth && (c == t->ncols || t->cols[c].aff == AFF_INTEGER) && !e->coll; }

/* key IN (SELECT of FROM d WHERE own); o: of's column there */
static Expr *in_partner(Arena *a, const FromItem *item, Expr *own, const Expr *of, int o, const Expr *key, const Source *src) {
    Select *q = select_alone(a, item, own);
    q->cols = arena_alloc(a, sizeof *q->cols);
    Expr *k = arena_alloc(a, sizeof *k);
    *k = (Expr){.kind = EX_COLUMN, .name = of->name, .star = o < 0 ? -1 : o + 1, .off = of->off, .end = of->end};
    q->cols[0] = (ResultCol){k, NULL, "k"};
    q->ncols = 1;
    q->off = of->off;
    Expr *in = arena_alloc(a, sizeof *in);
    *in = (Expr){.kind = EX_IN, .a = access_rebased(a, key, src), .sub = q, .off = of->off, .end = of->end, .bound = true};
    in->cache = &in->cache_store;
    in->in = arena_alloc(a, sizeof *in->in);
    return in;
}

const Expr *cold_partner_sets(Scan *sc, int k, const Expr *own, bool *all) {
    const SourceList *sl = sc->sl;
    Arena *a = sc->ctx->arena;
    const Table *t = sl->src[k].t;
    const Expr *w;
    int from, open = 0;
    for (int d = 0; d < sl->n; d++) {
        const Source *s = &sl->src[d];
        const FromItem *item = &sc->items[d];
        if (d == k || !access_own_terms(sc, d)) continue;
        open++;
        if ( sc->fills[d] || s->lateral || s->t->gen || s->t->stream || s->t->auto_index || !item->name || item->sub || item->is_func || item->names) continue;
        Expr *its = select_alone_terms(sc, d);
        if (!its || table_rows(s->t) > (size_t)t->origin->root_rows) continue;
        for (int i = 0; access_term(sc, i, &w, &from); i++) {
            if (w->kind != EX_BINARY || w->op != OP_EQ || w->coll || w->rown || sc->fills[from]) continue;
            const bool left = access_level_col(sl, k, w->a) >= 0;
            const Expr *key = left ? w->a : w->b, *of = left ? w->b : w->a;
            const int c = access_level_col(sl, k, key), o = access_level_col(sl, d, of);
            if (c < 0 || o < 0 || !whole_number(t, key, c) || !whole_number(s->t, of, o) || !of->name) continue;
            Expr *in = in_partner(a, item, its, of, o == s->t->ncols ? -1 : o, key, &sl->src[k]);
            if (own) {
                Expr *both = arena_alloc(a, sizeof *both);
                *both = (Expr){.kind = EX_BINARY, .op = OP_AND, .a = (Expr *)own, .b = in, .off = in->off, .end = in->end};
                own = both;
            } else {
                own = in;
            }
            open--;
            break;
        }
    }
    *all = !open;
    return own;
}
