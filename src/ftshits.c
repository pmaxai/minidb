/* The rows of a keyword search as those of the table whose texts it searches:
 *
 *   SELECT … FROM chunks_fts JOIN chunks c ON c.id = chunks_fts.rowid
 *   WHERE chunks_fts MATCH 'copper OR orbit'
 *   ORDER BY 0.7 * vec_distance_cosine(c.e, …) + 0.3 * bm25(chunks_fts) LIMIT 10
 *
 * is a query on chunks alone (starjoin.c), whose ids are IN the set of the
 * rows that match, and bm25() a value for each of its rows, all worked out
 * at once from the postings: then distances and scores go together in blocks
 * (colexpr.c), and groups by the columns' copies, instead of a row at a time
 * through the join.
 * Memory: the query's arena. */
#include "ftshits.h"

#include "colindex.h"
#include "fts_match.h"
#include "keyidx.h"

#include <string.h>

/* The rows of source d, an fts5 table, that its MATCH w alone finds (NULL: not
 * so, or not known soon). */
const Hits *hits_of(Scan *sc, int d, Table *base) {
    const Expr *own = access_own_terms(sc, d);
    if (!own || own->kind != EX_MATCH) return NULL;
    Scan *o = access_alone(sc, d);
    DbError scratch = {0};
    o->ctx->err = &scratch;
    Value q;
    scan_narrow(o, own);
    if (o->failed || !o->ix || o->match != own || !eval_expr(o->ctx, own->b, &q)) return NULL;
    Hits *h = arena_alloc(sc->ctx->arena, sizeof *h);
    *h = (Hits){.fts = sc->sl->src[d].t, .base = base, .match = own, .q = q, .pos = o->ix, .n = o->ix_n, .exact = o->exact, .ctx = o->ctx};
    return h;
}

/* Has t the rowids *first, *first + 1, …, in this order? */
static bool dense(Table *t, int64_t *first) {
    const size_t n = t->rows.len;
    *first = n ? t->rows.items[0]->rowid : 0;
    return n && colidx_rowid_ordered(t) && (uint64_t)t->rows.items[n - 1]->rowid - (uint64_t)*first == n - 1;
}

const HitScores *hits_scores(const Hits *h, const Expr *aux) {
    Arena *a = h->ctx->arena;
    const double *w = NULL;
    if (aux && !fts_weights(h->ctx, aux, h->fts->fts, &w)) return NULL;
    const size_t nw = sizeof *w * (size_t)h->fts->fts->ncols;
    for (const HitScores *x = h->scores; x; x = x->next) {
        if (!w == !x->w && (!w || memcmp(w, x->w, nw) == 0)) return x;
    }
    HitScores *x = arena_alloc(a, sizeof *x);
    const uint32_t *pos;
    const double *score;
    size_t n;
    if (!fts_match_scores(h->ctx, h->match->fts, h->q, h->pos, h->n, w, &pos, &score, &n)) return NULL;
    const size_t rows = h->base->rows.len;
    int64_t from, to = 0;
    const bool runs = dense(h->fts, &from) && dense(h->base, &to);
    *x = (HitScores){.w = w, .base = h->base, .next = h->scores, .kind = arena_alloc(a, rows + 1), .real = arena_alloc(a, sizeof(int64_t) * (rows + 1))};
    for (size_t i = 0; i < n; i++) {
        const int64_t at = runs ? from + (int64_t)pos[i] - to : rowid_position(h->base, h->fts->rows.items[pos[i]]->rowid);
        if (at < 0 || (uint64_t)at >= rows) continue;
        x->kind[at] = 2;
        memcpy(&x->real[at], &score[i], sizeof score[i]);
    }
    ((Hits *)h)->scores = x;
    return x;
}

bool hit_score(const HitScores *x, Value id, Value *out) {
    const long at = id.type == VT_INT ? rowid_position(x->base, id.u.i) : -1;
    *out = v_null();
    if (at < 0 || !x->kind[at]) return true;
    double d;
    memcpy(&d, &x->real[at], sizeof d);
    *out = v_real(d);
    return true;
}

/* key IN (the rowids of the hits), as a subquery that has run. */
Expr *hits_in(const Hits *h, Expr *key) {
    static const Expr rowid = {.kind = EX_COLUMN, .name = "rowid", .aff = AFF_INTEGER, .col = -1, .bound = true};
    Arena *a = h->ctx->arena;
    const uint32_t *pos = h->pos;
    size_t n = h->n;
    const double *score;
    if (!h->exact && !fts_match_scores(h->ctx, h->match->fts, h->q, h->pos, h->n, NULL, &pos, &score, &n)) return NULL;
    Value *ids = arena_alloc_raw(a, sizeof *ids * (n + 1));
    int64_t first;
    const bool runs = dense(h->fts, &first);
    for (size_t i = 0; i < n; i++) ids[i] = v_int(runs ? first + (int64_t)pos[i] : h->fts->rows.items[pos[i]]->rowid);
    Select *sub = arena_alloc(a, sizeof *sub);
    const Expr **res = arena_alloc(a, sizeof *res);
    res[0] = &rowid;
    sub->res = res;
    sub->res0 = &rowid;
    sub->nres = 1;
    sub->ran = sub->cached = true;
    sub->cache = ids;
    sub->ncache = n;
    Expr *in = arena_alloc(a, sizeof *in);
    *in = (Expr){.kind = EX_IN, .a = key, .sub = sub, .off = h->match->off, .end = h->match->end, .bound = true};
    in->cache = &in->cache_store;
    in->in = arena_alloc(a, sizeof *in->in);
    return in;
}
