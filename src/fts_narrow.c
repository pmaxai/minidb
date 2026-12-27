/* One-table scans of fts5 tables: the rows a `t MATCH constant` can find,
 * and the best ones of ORDER BY rank LIMIT k (scan_narrow_match,
 * scan_rank_topk in exec_int.h). */
#include "colindex.h"
#include "exec_int.h"
#include "fts.h"
#include "fts_cold.h"
#include "fts_index.h"
#include "fts_index_int.h"
#include "fts_match.h"
#include "fts_query.h"

#include <math.h>
#include <string.h>

/* A `t MATCH constant` term of an AND chain on this fts5 table. */
const Expr *fts_match_term(const Expr *w, const Table *t, bool runs) {
    if (!w) return NULL;
    if (w->kind == EX_BINARY && w->op == OP_AND) {
        const Expr *e = fts_match_term(w->a, t, runs);
        return e ? e : fts_match_term(w->b, t, runs);
    }
    if (w->kind != EX_MATCH || !w->fts || fts_match_table(w->fts) != t || !w->b) return NULL;
    return w->b->konst || (runs && reads_no_row(NULL, w->b)) ? w : NULL;
}

bool fts_by_rank(const Expr *e, const FtsMatchCache *fc, bool plain) {
    if (!e || e->kind != EX_FTS_AUX || !e->fts_slot || *e->fts_slot != fc || fc->and_prev) return false;
    if (e->fts_fn == FTS_FN_RANK) return !plain || !e->fts_w;
    if (e->fts_fn != FTS_FN_BM25 || (plain && e->nargs > 1)) return false;
    for (int i = 1; i < e->nargs; i++) {
        if (!e->args[i]->konst) return false;
    }
    return true;
}

static void note_ranked(Db *db, int64_t k, const Expr *e) {
    plan_note(db, "TOP %lld BY %s FROM THE POSTINGS", (long long)k, e->fts_fn == FTS_FN_RANK ? "rank" : "bm25()");
}

/* The fts5 item that the column `rank` (or t.rank) of an unbound term means. */
static int ranked_item(const SourceList *sl, const Expr *e) {
    if (!e || e->kind != EX_COLUMN || !e->name || ascii_casecmp_n(e->name, strlen(e->name), "rank", 4) != 0) return -1;
    for (int k = 0; k < sl->n; k++) {
        const Source *s = &sl->src[k];
        if (s->t->fts && table_find_column(s->t, "rank") < 0 && (!e->table || ascii_casecmp_n(e->table, strlen(e->table), s->name, strlen(s->name)) == 0)) return k;
    }
    return -1;
}

bool fts_rank_set(EvalCtx *ctx, FromItem *it, Source *s, const Expr *text) {
    const Value v = text->kind == EX_LITERAL ? text->lit : v_text("", 0);
    if (v.type == VT_NULL) return true; /* (a parameter without a value yet: as if not said) */
    double *w = arena_alloc(ctx->arena, sizeof *w * ((size_t)s->t->ncols + 1));
    char *rank = arena_strndup(ctx->arena, v.type == VT_TEXT ? v.u.s : "", v.type == VT_TEXT ? v.n : 0);
    if (!fts_rank_weights(rank, s->t->ncols, w)) {
        db_error(ctx->err, "syntax_error", text->off, "invalid rank function for fts5 table %s: %s", s->t->name, rank);
        db_error_hint(ctx->err, "expected rank MATCH 'bm25(10.0, 5.0)': bm25 with a weight per column");
        return false;
    }
    s->rank_w = it->rank_w = w;
    return true;
}

bool fts_rank_terms(EvalCtx *ctx, Select *s, SourceList *sl, Expr **where) {
    Expr *e = *where;
    if (!e) return true;
    if (e->kind == EX_BINARY && e->op == OP_AND) {
        if (!fts_rank_terms(ctx, s, sl, &e->a) || !fts_rank_terms(ctx, s, sl, &e->b)) return false;
        if (!e->a || !e->b) *where = e->a ? e->a : e->b;
        return true;
    }
    const bool match = e->kind == EX_MATCH && !e->negated, equal = e->kind == EX_BINARY && e->op == OP_EQ;
    if (!match && !(equal && e->b->kind == EX_LITERAL && e->b->lit.type == VT_TEXT)) return true;
    const int k = ranked_item(sl, e->a);
    if (k < 0) return true;
    if (!fts_rank_set(ctx, &s->from[k], &sl->src[k], e->b)) return false;
    *where = NULL; /* (it says how, not which rows) */
    return true;
}

/* How many of the n positions pos (NULL: 0 … n-1) come before rowid id. */
static size_t before(const Table *t, const uint32_t *pos, size_t n, int64_t id) {
    size_t from = 0, to = n;
    while (from < to) {
        const size_t mid = (from + to) / 2;
        if (t->rows.items[pos ? pos[mid] : mid]->rowid < id) from = mid + 1;
        else to = mid;
    }
    return from;
}

enum { FEW_FOUND = 64 };

/* Of the positions pos, ascending, those that where's bounds of the rowid
 * and `rowid IN (…)` let through. */
static size_t by_rowid(Scan *sc, Table *t, const Expr *where, uint32_t **pos, size_t n) {
    int64_t lo, hi;
    if (!n || !colidx_rowid_ordered(t)) return n;
    if (scan_rowid_bounds(sc, t, where, &lo, &hi)) {
        const size_t from = before(t, *pos, n, lo);
        n = lo > hi ? from : hi == INT64_MAX ? n : before(t, *pos, n, hi + 1);
        *pos += from;
        n -= from;
    }
    const int64_t *ids;
    int nids;
    if (n <= FEW_FOUND || !scan_rowid_list(sc, t, where, true, &ids, &nids)) return n;
    size_t m = 0;
    int k = 0;
    if ((size_t)nids * 16 < n) { /* (each looked up) */
        uint32_t *few = arena_alloc_raw(sc->ctx->arena, sizeof *few * ((size_t)nids + 1));
        for (; k < nids; k++) {
            const size_t i = before(t, *pos, n, ids[k]);
            if (i < n && t->rows.items[(*pos)[i]]->rowid == ids[k]) few[m++] = (*pos)[i];
        }
        *pos = few;
        return m;
    }
    for (size_t i = 0; i < n && k < nids; i++) {
        const int64_t id = t->rows.items[(*pos)[i]]->rowid;
        while (k < nids && ids[k] < id) k++;
        if (k < nids && ids[k] == id) (*pos)[m++] = (*pos)[i];
    }
    return m;
}

bool scan_rank_late(Scan *sc, const Expr *where, const Expr **own) {
    Table *t = sc->sl->src[0].t;
    const Expr *m = *own = t->fts ? fts_match_term(where, t, true) : NULL;
    int64_t lo, hi;
    const int64_t *ids;
    int nids;
    if (!m || m == where || scan_rowid_list(sc, t, where, false, &ids, &nids)) return false;
    if (!scan_rowid_bounds(sc, t, where, &lo, &hi)) return true;
    if (lo > hi) return false;
    const size_t rows = t->rows.len;
    if (!rows || !colidx_rowid_ordered(t)) return (uint64_t)hi - (uint64_t)lo > (uint64_t)t->root_rows / 4;
    return (hi == INT64_MAX ? rows : before(t, NULL, rows, hi + 1)) - before(t, NULL, rows, lo) > rows / 4;
}

/* The positions, ascending, of the rows of ix that can match tree, the query
 * of `t MATCH q` w, copied (a later step may rebuild the index); *exact: they
 * all do. False: any row can. */
static bool found_by(FtsIndex *ix, const Expr *w, FqNode *tree, Arena *a, uint32_t **pos, size_t *n, bool *exact) {
    const int only = w->fts->only_col;
    *exact = only < 0 && fts_cands_exact(tree);
    /* `col MATCH q`: q's NOT must not drop rows whose other columns hold
     * its right side (the restricted tree is not exact: no subtraction) */
    if (only >= 0) tree = fts_query_restrict(a, tree, fts_match_table(w->fts)->fts->ncols, only);
    const FtsCand c = fts_index_candidates(ix, tree, a);
    if (c.all) return false;
    *pos = arena_alloc_raw(a, sizeof **pos * (c.n + 1));
    if (c.n) memcpy(*pos, c.pos, sizeof **pos * c.n);
    fts_index_positions(ix, *pos, c.n);
    *n = c.n;
    return true;
}

/* `t MATCH q`: only the rows the posting index finds for q (a superset of
 * the matching rows, in row order); WHERE still tests each, unless they are
 * exactly those. */
bool scan_narrow_match(Scan *sc, Table *t, const Expr *where) {
    const Expr *w = fts_match_term(where, t, true);
    if (!w) return false;
    EvalCtx *ctx = sc->ctx;
    fts_index_offer(ctx->db, t);
    FtsIndex *ix = fts_index_get(t, ctx->arena);
    if (!ix || fts_index_is_cold(ix)) return false; /* (the stand-in has only rows that match) */
    Value q;
    DbError *saved = ctx->err, scratch = {0};
    ctx->err = &scratch;
    bool ok = eval_expr(ctx, w->b, &q);
    FqNode *tree = ok ? fts_match_query(ctx, w->fts, q) : NULL;
    size_t n;
    if (tree && w == where && fts_by_rank(sc->topk_e, w->fts, true) && sc->topk_k > 0 &&
        fts_rank_one_word(ctx, w->fts, q, (size_t)sc->topk_k, &sc->ix, &n)) {
        ctx->err = saved;
        sc->ix_n = n;
        sc->narrowed = true;
        plan_note(ctx->db, "SEARCH %s USING FTS5 POSTINGS (MATCH)", sc->sl->src[0].name);
        note_ranked(ctx->db, sc->topk_k, sc->topk_e);
        return true;
    }
    ctx->err = saved;
    if (!tree) return false; /* WHERE reports it */
    uint32_t *pos = NULL;
    bool exact;
    if (!found_by(ix, w, tree, ctx->arena, &pos, &n, &exact)) return false;
    sc->exact = exact && w == where;
    sc->ix_n = w == where ? n : by_rowid(sc, t, where, &pos, n);
    sc->ix = pos;
    sc->narrowed = true;
    sc->match = w;
    plan_note(ctx->db, "SEARCH %s USING FTS5 POSTINGS (MATCH)", sc->sl->src[0].name);
    return true;
}

/* ---- as a join level ---- */

struct MatchLevel {
    const Expr *w;       /* t MATCH a text of the levels before */
    const FqNode *tree;  /* the last round's query, … */
    uint32_t *list;      /* … its rows, cap of them have room, … */
    size_t n, cap;
    bool exact;          /* … each of which matches */
};

static const Expr *match_term(const Scan *sc, int k, const Expr *w) {
    if (!w) return NULL;
    if (w->kind == EX_BINARY && w->op == OP_AND) {
        const Expr *e = match_term(sc, k, w->a);
        return e ? e : match_term(sc, k, w->b);
    }
    if (w->kind != EX_MATCH || !w->fts || !w->b || !w->a || access_src_of_col(sc->sl, w->a->col) != k) return NULL;
    return access_key_ok(sc->sl, sc->lvl, k, w->b) ? w : NULL;
}

struct MatchLevel *match_level_find(Scan *sc, int k, const Expr *where) {
    const Table *t = sc->sl->src[k].t;
    if (!t->fts || t->stream || t->gen) return NULL;
    const Expr *w = match_term(sc, k, access_cond(sc, where, k, 0));
    for (int j = 1; j < sc->sl->n && !w; j++) w = match_term(sc, k, access_cond(sc, where, k, j));
    if (!w) return NULL;
    struct MatchLevel *ml = arena_alloc(sc->ctx->arena, sizeof *ml);
    ml->w = w;
    return ml;
}

const Expr *match_level_term(const struct MatchLevel *ml) { return ml->w; }

bool match_level_rows(Scan *sc, int k, struct MatchLevel *ml, const uint32_t **list, size_t *n, bool *exact) {
    EvalCtx *ctx = sc->ctx;
    Arena *a = ctx->arena;
    Table *t = sc->sl->src[k].t;
    if (!ml->tree) fts_index_offer(ctx->db, t);
    FtsIndex *ix = fts_index_get(t, a);
    if (!ix || fts_index_is_cold(ix)) return false;
    DbError *saved = ctx->err, scratch = {0};
    ctx->err = &scratch;
    Value q;
    FqNode *tree = eval_expr(ctx, ml->w->b, &q) ? fts_match_query(ctx, ml->w->fts, q) : NULL;
    ctx->err = saved;
    if (!tree) return false; /* (the condition reports it) */
    if (tree != ml->tree) {
        const ArenaMark m = arena_mark(a);
        uint32_t *pos;
        size_t found;
        ml->tree = NULL;
        if (!found_by(ix, ml->w, tree, a, &pos, &found, &ml->exact)) {
            arena_release(a, m);
            return false;
        }
        uint32_t *keep = xmalloc(sizeof *keep * (found + 1)); /* (the memory of finding them goes, round for round) */
        memcpy(keep, pos, sizeof *keep * found);
        arena_release(a, m);
        if (found > ml->cap || !ml->list) ml->list = arena_alloc_raw(a, sizeof *ml->list * (ml->cap = found + found / 2 + 64));
        memcpy(ml->list, keep, sizeof *keep * found);
        free(keep);
        ml->n = found;
        ml->tree = tree;
    }
    *list = ml->list;
    *n = ml->n;
    *exact = ml->exact;
    return true;
}

bool scan_rank_topk(Scan *sc, const Select *s, const ResultCol *rcs, const int *ref, int64_t k) {
    const Expr *w = sc->match;
    if (!w || !sc->ix || w != s->where || s->distinct || s->norder < 1 || k < 0) return true;
    const Expr *e = ref[0] >= 0 ? rcs[ref[0]].e : s->order[0].e;
    FtsMatchCache *fc = w->fts;
    if (!fts_by_rank(e, fc, false)) return true;
    EvalCtx *ctx = sc->ctx;
    Value q;
    const double *weights;
    if (!eval_expr(ctx, w->b, &q) || !fts_weights(ctx, e, fts_match_table(fc)->fts, &weights)) return false;
    const uint32_t *pos;
    size_t n;
    /* sc->ix: the candidates of this very MATCH (narrow_by_match) */
    if (!fts_match_topk(ctx, fc, q, sc->ix, sc->ix_n, (size_t)k, s->order[0].desc, true, weights, &pos, &n)) {
        return ctx->err->code == NULL; /* unusable without an error: scan all candidates */
    }
    sc->ix = pos;
    sc->ix_n = n;
    note_ranked(ctx->db, k, e);
    return true;
}

/* ---- how many rows ---- */

static double phrase_rows(FtsIndex *ix, const FqPhrase *p, Arena *a) {
    double least = INFINITY;
    for (int i = 0; i < p->nterms; i++) {
        size_t np;
        double n = 0;
        if (!p->terms[i].len) continue;
        Posting *const *x = fts_term_postings(ix, &p->terms[i], &np, a);
        for (size_t j = 0; j < np; j++) n += x[j]->n;
        least = n < least ? n : least;
    }
    return least;
}

/* Of all rows; words are taken to have little to do with one another. */
static double tree_rows(FtsIndex *ix, const FqNode *q, double all, Arena *a) {
    if (q->kind == FQ_PHRASE) {
        double least = INFINITY;
        for (int i = 0; i < q->nphrases; i++) {
            const double n = phrase_rows(ix, &q->phrases[i], a);
            least = n < least ? n : least;
        }
        return least;
    }
    const double l = tree_rows(ix, q->l, all, a);
    if (q->kind == FQ_NOT) return l;
    const double r = tree_rows(ix, q->r, all, a), least = l < r ? l : r, both = 2 * l * r / (all + 1);
    return q->kind == FQ_OR ? l + r : both < least ? both : least;
}

double fts_rows_about(EvalCtx *ctx, const Expr *w) {
    const Table *t = fts_match_table(w->fts);
    const double all = (double)t->rows.len;
    FtsIndex *ix = fts_index_get((Table *)t, ctx->arena);
    DbError *saved = ctx->err, scratch = {0};
    Value q;
    if (!ix || fts_index_is_cold(ix)) return all;
    ctx->err = &scratch;
    const FqNode *tree = eval_expr(ctx, w->b, &q) ? fts_match_query(ctx, w->fts, q) : NULL;
    ctx->err = saved;
    const double n = tree ? tree_rows(ix, tree, all, ctx->arena) : all;
    return n < all ? n : all;
}
