/* ORDER BY a distance or an fts5 rank LIMIT k over a join: SELECT d.title
 * FROM chunks c JOIN docs d ON d.id = c.doc_id ORDER BY
 * vec_distance_cosine(c.emb, …) LIMIT 10; also by a score made of one
 * (1 - distance, score.c), then of one table as well. The nearest (best) rows of that
 * one table are found as in a query of it alone (vector index, int8 copy,
 * postings), some more than k, and only they are joined; of one table alone,
 * the best rows of a MATCH (or the nearest of all), which the other conditions
 * then test. If too few come
 * through the join, more of them are taken, up to an eighth of the table;
 * then the join runs as ever. Rows left out come after all rows joined, so
 * k rows from the join are the answer. */
#include "cold.h"
#include "colindex.h"
#include "exec_int.h"
#include "fts_match.h"
#include "select_int.h"
#include "vecscan.h"

#include <math.h>
#include <string.h>

/* The source whose distance or rank e is, or -1; *own: e as a query of
 * that table alone has it. */
static int ranked_source(const Scan *sc, const Expr *e, const Expr **own) {
    const SourceList *sl = sc->sl;
    if (e->kind == EX_FTS_AUX) {
        for (int k = 0; k < sl->n; k++) {
            if (!sl->src[k].t->fts || !fts_by_rank(e, sl->src[k].match, false)) continue;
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

bool same_score(const Scan *sc, const Expr *x, const Expr *y) {
    if (x == y) return true;
    Score s1, s2;
    if (!score_of(sc->ctx, x, &s1) || !score_of(sc->ctx, y, &s2) || !score_steps_same(&s1, &s2)) return false;
    const Expr *a = NULL, *b = NULL, *p = NULL, *q = NULL;
    int m1, m2, c1, c2;
    const int k = ranked_source(sc, s1.in, &a);
    if (k < 0 || ranked_source(sc, s2.in, &b) != k || a->kind != EX_FUNC || b->kind != EX_FUNC) return false;
    const Source *src = &sc->sl->src[k];
    if (!vec_distance_term(a, src, &m1, &c1, &p) || !vec_distance_term(b, src, &m2, &c2, &q) || m1 != m2 || c1 != c2) return false;
    Value u, v;
    if (!eval_expr(sc->ctx, p, &u) || !eval_expr(sc->ctx, q, &v)) return false;
    return u.type == v.type && u.n == v.n && u.type == VT_VECTOR && memcmp(u.u.v, v.u.v, sizeof(float) * u.n) == 0;
}

bool join_topk_plan(JoinTopk *j, Scan *sc, const Expr *e, const OrderTerm *by, int64_t most) {
    const SourceList *sl = sc->sl;
    if (!sl->n || sc->rj || sc->done || most < 1) return false;
    Score in;
    if (!score_of(sc->ctx, e, &in) || in.agg) return false;
    j->src = ranked_source(sc, in.in, &j->e);
    if (j->src < 0) return false;
    const Table *t = sl->src[j->src].t;
    j->rows = table_rows(t);
    if (t->gen || j->rows < 256 || (uint64_t)most > j->rows / 32) return false;
    j->order = j->by = *by;
    j->order.e = (Expr *)j->e;
    j->score = NULL;
    j->nones = j->late = false;
    j->exact = in.n > 0;
    if (in.n) {
        j->score = access_rebased(sc->ctx->arena, e, &sl->src[j->src]);
        j->order.desc = by->desc != in.down;
        j->order.nulls = (by->nulls ? by->nulls == 1 : !by->desc) ? 1 : 2; /* (without a distance, no score either) */
    }
    j->take = (size_t)most * 4 + 32;
    j->fit = 0;
    j->needed = 0;
    j->join_ns = 0;
    j->given = NULL;
    return true;
}

/* A subquery that runs for each row: the runs after one where the nearest
 * rows were no help do without them, more of them each time (up to SKIPS):
 * looking takes longer than a join that finds a few rows by a key. */
bool join_topk_skip(Select *s) {
    if (!s->near_skip) return false;
    s->near_skip--;
    return true;
}

void join_topk_told(Select *s, bool help) {
    enum { SKIPS = 63 };
    if (!s->correlated) return;
    s->near_skips = help ? 0 : s->near_skips < SKIPS ? (unsigned char)(s->near_skips * 2 + 1) : SKIPS;
    s->near_skip = s->near_skips;
}

enum { SURE = 16 }; /* rows that tell which share of the nearest is joined */
enum { MORE = 2 }; /* so many times more of the nearest rows than would do on average */

enum { SOME = 1000, SOME_NS = 600, ROW_NS = 4000, FOUND_NS = 200 }; /* one of the nearest that is joined (up to SOME are cheap to find); a row that the join finds, and its distance */

double join_topk_ns(const JoinTopk *j) {
    if (!j->needed) return 0;
    const double rounds = (double)j->needed * ((double)j->needed < SOME ? SOME_NS : ROW_NS);
    return j->join_ns && j->join_ns < rounds ? j->join_ns : rounds;
}

bool join_topk_next(JoinTopk *j, Select *s, int64_t most, size_t got) {
    const bool rank = j->e->kind == EX_FTS_AUX;
    const double seen = rank ? 0 : (double)most * MORE * (double)j->take / (double)(got + 1); /* (as the last round had them) */
    if (seen > (double)j->rows / 8) return false;
    /* (one table: 1 row to begin with; if a good part is there, seen tells how many it takes) */
    j->take *= s->nfrom == 1 && !got ? 64 : got >= SURE && (int64_t)got >= most / 8 ? 2 : 8;
    if (j->take < j->needed / MORE) j->take = j->needed;
    if ((double)j->take < seen) j->take = (size_t)seen;
    const double looked_at = (double)j->take < j->among ? (double)j->take : j->among;
    const bool more = j->take <= j->rows / 8 && (!j->join_ns || looked_at * (looked_at < SOME ? SOME_NS : ROW_NS) < j->join_ns);
    if (!more) join_topk_told(s, false);
    if (j->needed < j->take) j->needed = j->take; /* (known better now) */
    return more;
}

bool join_topk_first(JoinTopk *j, Select *s, const SourceList *sl, EvalCtx *ctx, int64_t most) {
    double found = 1, all = (double)j->rows; /* (those among which the best are looked for: that its own conditions let through) */
    if (j->e->kind == EX_FTS_AUX) { /* (the best rows of a MATCH: a pass over all it finds, for every eight times as many; a rank costs as much as a look into the row) */
        enum { PASS_NS = 25, JOIN_NS = 600, RANK_NS = 1500 };
        const double least = own_least(ctx, s, sl, j->src, &found, &all), part = (found > 1 ? found : 1) / (all + 1), take = (double)most * 2 / part;
        if (least + found * RANK_NS < PASS_NS * all + (take < all ? take : all) * JOIN_NS) return true;
        if (take > (double)j->take && take < all / 8) j->take = (size_t)take; /* (enough for the first round) */
        return false;
    }
    if (join_topk_skip(s)) return true;
    if (s->subs && !bind_unrun(ctx)) return true; /* (an unknown name: the join says so) */
    const double ns = own_least(ctx, s, sl, j->src, &found, &all), needed = (double)most * MORE * (all > 1 ? all : 1) / (found > 1 ? found : 1);
    const bool first = ns + found * FOUND_NS < (needed < all / 8 ? needed : all) * (needed < SOME ? SOME_NS : ROW_NS);
    if (ns < INFINITY) {
        j->needed = needed < (double)j->rows ? (size_t)needed + 1 : j->rows;
        if (j->needed + 8 < j->take) j->take = j->needed + 8;
        j->join_ns = ns + found * FOUND_NS;
        j->among = all;
        join_topk_told(s, !first);
    }
    return first;
}

/* The rows given, as far as own lets them through. */
static bool given_rows(const JoinTopk *j, Scan *o, const Expr *own) {
    EvalCtx *ctx = o->ctx;
    const Value *row = ctx->row;
    const int64_t rowid = ctx->rowid;
    uint32_t *ix = arena_alloc_raw(ctx->arena, sizeof *ix * (j->ngiven + 1));
    size_t n = 0;
    bool ok = true;
    for (size_t i = 0; ok && i < j->ngiven; i++) {
        const Row *r = o->sl->src[0].t->rows.items[j->given[i]];
        bool yes = true;
        ctx->row = r->vals;
        ctx->rowid = r->rowid;
        ok = !own || eval_test(ctx, own, false, &yes);
        if (ok && yes) ix[n++] = j->given[i];
    }
    ctx->row = row;
    ctx->rowid = rowid;
    o->ix = ix;
    o->ix_n = n;
    o->next = 0;
    o->narrowed = true;
    o->failed = !ok;
    return ok;
}

/* The column of the ranked table that a GROUP BY term is, or equals by a
 * condition of the join; -2: none. */
static int group_column(const JoinTopk *j, const Scan *sc, const Select *s) {
    const SourceList *sl = sc->sl;
    for (int i = 0; i < s->ngroup; i++) {
        const Expr *g = s->group[i], *w;
        int from;
        if (g->kind != EX_COLUMN || g->depth) continue;
        if (sl->n == 1) return g->col;
        if (access_src_of_col(sl, g->col) == j->src) return access_level_col(sl, j->src, g);
        for (int t = 0; access_term(sc, t, &w, &from); t++) {
            if (sc->fills[from] || w->kind != EX_BINARY || w->op != OP_EQ || w->coll || w->a->kind != EX_COLUMN || w->b->kind != EX_COLUMN) continue;
            const Expr *other = !w->a->depth && w->a->col == g->col ? w->b : !w->b->depth && w->b->col == g->col ? w->a : NULL;
            if (other && !other->depth && access_src_of_col(sl, other->col) == j->src && other->aff == g->aff) return access_level_col(sl, j->src, other);
        }
    }
    return -2;
}

bool join_topk_mates(const JoinTopk *j, const Scan *sc, const Select *s, uint32_t **rows, size_t *n) {
    enum { NONES = 64, MATES = 8192 };
    const Scan *o = sc->sl->n > 1 ? sc->outer : sc;
    Table *t = o->sl->src[0].t;
    EvalCtx *ctx = o->ctx;
    const Value *row = ctx->row;
    const int64_t rowid = ctx->rowid;
    const int c = group_column(j, sc, s);
    uint32_t *out = arena_alloc_raw(ctx->arena, sizeof *out * MATES);
    int nones = 0;
    bool ok = c >= 0 && c < t->ncols && !t->origin; /* (a stand-in has other rows in the next round) */
    *n = 0;
    for (size_t i = 0; ok && i < o->ix_n; i++) {
        const Row *r = t->rows.items[o->ix[i]];
        const uint32_t *pos;
        size_t m;
        Value v;
        ctx->row = r->vals;
        ctx->rowid = r->rowid;
        ok = eval_silent(ctx, j->e, &v);
        if (!ok || v.type != VT_NULL) continue;
        ok = ++nones <= NONES && r->vals[c].type != VT_NULL && colidx_equal(t, c, r->vals[c], ctx->arena, &pos, &m) && *n + m <= MATES;
        if (ok) memcpy(out + *n, pos, sizeof *out * m), *n += m;
    }
    ctx->row = row;
    ctx->rowid = rowid;
    *rows = out;
    return ok;
}

bool join_topk_best(JoinTopk *j, Scan *o, const Expr *own, bool *all) {
    enum { FEW = 64 }; /* (among so few vec_topk looks for none) */
    const bool rank = j->e->kind == EX_FTS_AUX;
    if (j->given) {
        *all = false;
        return given_rows(j, o, own);
    }
    o->topk_exact = j->exact;
    if (!j->order.desc) {
        o->topk_last = j->order.nulls == 2;
        o->topk_e = j->e;
        o->topk_k = (int64_t)j->take;
        o->topk_only = o->sl->src[0].t->origin != NULL; /* (else the query reads it in blocks) */
    }
    scan_narrow(o, own);
    if (o->failed || o->topk_none) return false;
    const Table *t = o->sl->src[0].t; /* (now: it may have been a stand-in) */
    if (t->stream) return false; /* (a block of its rows at a time) */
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
    j->nones = o->topk_nones;
    *all = best ? there < j->take : there <= j->take || (there <= FEW && o->ix_n == there);
    if (!*all && !best && o->ix_n == there && there > j->take * 2) return false; /* (nothing was left out) */
    if (!*all && !rank && !j->order.desc) *all = scan_past_cap(o, own, j->e);
    if (t->origin && o->rows_read) *all = t->rows.len < j->take; /* (the stand-in has no more than the best ones) */
    return true;
}

static bool best_joined(JoinTopk *j, Scan *sc, const Select *s, bool *all) {
    const int k = j->src;
    EvalCtx *ctx = sc->ctx;
    Arena *a = ctx->arena;
    if (sc->sl->n == 1) {
        if (!join_topk_best(j, sc, j->late ? j->own : s->where, all)) return false;
        if (j->late) { /* (own holds for these rows; the copies would test it once more, and take it for all of WHERE) */
            sc->exact = false;
            sc->cc_n = sc->cc_nlike = sc->cc_nexpr = 0;
        }
        return true;
    }
    sc->first = k + 1;
    Source *src = &sc->sl->src[k];
    const Table *stand_in = src->t->origin ? src->t : NULL;
    if (stand_in) access_terms(sc, s->where);
    const Expr *own = stand_in ? access_own_terms(sc, k) : NULL;
    const bool cold = stand_in && (!src->t->fts || (own && own->kind == EX_MATCH && !src->t->cold_work)); /* (its rows first: those of the others go by them) */
    if (cold && !src->t->fts) {
        bool all_told;
        own = cold_partner_sets(sc, k, own, &all_told);
        if (all_told && j->fit && j->fit < j->take) j->take = j->fit;
    }
    j->fit = 0;
    if (!cold) scan_narrow(sc, s->where);
    if (!cold && (sc->failed || (sc->ord ? sc->ord[0] : 0) != k || sc->fills[k] || src->t->stream || src->t->rows.len < ROWS_FROM(256))) return false;
    Source *one = arena_alloc(a, sizeof *one);
    *one = *src;
    one->base = 0;
    one->join_base = src->base + 1;
    SourceList *list = arena_alloc(a, sizeof *list);
    *list = (SourceList){.src = one, .n = 1, .width = src->t->ncols + 1};
    EvalCtx *oc = arena_alloc(a, sizeof *oc);
    *oc = *ctx;
    Scan *o = arena_alloc(a, sizeof *o);
    scan_init(o, list, &sc->items[k], oc);
    const bool got = join_topk_best(j, o, cold ? own : access_own_terms(sc, k), all);
    src->t = one->t; /* (read as a whole after all) */
    sc->failed = o->failed;
    if (!got) return false;
    if (cold) {
        scan_narrow(sc, s->where);
        if (sc->failed || (sc->ord ? sc->ord[0] : 0) != k || sc->fills[k]) return false;
    }
    sc->outer = o;
    return true;
}

/* Of the rows taken, those with the last score go: rows left out may have
 * it too (1 - d is the same number for distances that differ little), and
 * which of them come first is not decided by the distance. */
static bool drop_last(const JoinTopk *j, Scan *o) {
    EvalCtx *ctx = o->ctx;
    const Value *row = ctx->row;
    const int64_t rowid = ctx->rowid;
    const SortSpec by = {&j->by, 1};
    Value *v = arena_alloc_raw(ctx->arena, sizeof *v * (o->ix_n + 1));
    size_t worst = 0, n = 0;
    bool ok = true;
    for (size_t i = 0; ok && i < o->ix_n; i++) {
        const Row *r = o->sl->src[0].t->rows.items[o->ix[i]];
        ctx->row = r->vals;
        ctx->rowid = r->rowid;
        ok = eval_expr(ctx, j->score, &v[i]);
        if (ok && compare_keys(&by, &v[i], &v[worst]) > 0) worst = i;
    }
    ctx->row = row;
    ctx->rowid = rowid;
    if (!ok) return false;
    if (!o->ix_n || v[worst].type == VT_NULL) return true; /* (none without a distance is left out, nor one before these) */
    uint32_t *ix = arena_alloc_raw(ctx->arena, sizeof *ix * (o->ix_n + 1));
    for (size_t i = 0; i < o->ix_n; i++) {
        if (compare_keys(&by, &v[i], &v[worst]) < 0) ix[n++] = o->ix[i];
    }
    o->ix = ix;
    o->ix_n = n;
    return true;
}

bool join_topk_round(JoinTopk *j, Scan *sc, const Select *s, bool *all) {
    cold_unfill(sc);
    bool ok = best_joined(j, sc, s, all);
    if (ok && j->score && !*all) {
        ok = drop_last(j, sc->sl->n > 1 ? sc->outer : sc);
        if (!ok) sc->failed = true;
    }
    if (!ok) cold_unfill(sc);
    return ok;
}
