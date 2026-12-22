/* One-table scans of fts5 tables: the rows a `t MATCH constant` can find,
 * and the best ones of ORDER BY rank LIMIT k (scan_narrow_match,
 * scan_rank_topk in exec_int.h). */
#include "exec_int.h"
#include "fts.h"
#include "fts_cold.h"
#include "fts_index.h"
#include "fts_match.h"
#include "fts_query.h"

#include <string.h>

/* A `t MATCH constant` term of an AND chain on this fts5 table. */
const Expr *fts_match_term(const Expr *w, const Table *t) {
    if (!w) return NULL;
    if (w->kind == EX_BINARY && w->op == OP_AND) {
        const Expr *e = fts_match_term(w->a, t);
        return e ? e : fts_match_term(w->b, t);
    }
    if (w->kind != EX_MATCH || !w->fts || fts_match_table(w->fts) != t || !w->b || !w->b->konst) return NULL;
    return w;
}

bool fts_by_rank(const Expr *e, const FtsMatchCache *fc) {
    return e && e->kind == EX_FTS_AUX && e->fts_slot && *e->fts_slot == fc && !fc->and_prev &&
           (e->fts_fn == FTS_FN_RANK || (e->fts_fn == FTS_FN_BM25 && e->nargs == 1));
}

static void note_ranked(Db *db, int64_t k, const Expr *e) {
    plan_note(db, "TOP %lld BY %s FROM THE POSTINGS", (long long)k, e->fts_fn == FTS_FN_RANK ? "rank" : "bm25()");
}

/* `t MATCH q`: only the rows the posting index finds for q (a superset of
 * the matching rows, in row order); WHERE still tests each exactly. */
bool scan_narrow_match(Scan *sc, Table *t, const Expr *where) {
    const Expr *w = fts_match_term(where, t);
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
    if (tree && w == where && fts_by_rank(sc->topk_e, w->fts) && sc->topk_k > 0 &&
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
    /* `col MATCH q`: q's NOT must not drop rows whose other columns hold
     * its right side (the restricted tree is not exact: no subtraction) */
    if (w->fts->only_col >= 0) tree = fts_query_restrict(ctx->arena, tree, t->fts->ncols, w->fts->only_col);
    FtsCand c = fts_index_candidates(ix, tree, ctx->arena);
    if (c.all) return false;
    /* copied: a later statement step may rebuild the index */
    uint32_t *pos = arena_alloc_raw(ctx->arena, sizeof *pos * (c.n + 1));
    if (c.n) memcpy(pos, c.pos, sizeof *pos * c.n);
    fts_index_positions(ix, pos, c.n);
    sc->ix = pos;
    sc->ix_n = c.n;
    sc->narrowed = true;
    sc->match = w;
    plan_note(ctx->db, "SEARCH %s USING FTS5 POSTINGS (MATCH)", sc->sl->src[0].name);
    return true;
}

bool scan_rank_topk(Scan *sc, const Select *s, const ResultCol *rcs, const int *ref, int64_t k) {
    const Expr *w = sc->match;
    if (!w || !sc->ix || w != s->where || s->distinct || s->norder < 1 || k < 0) return true;
    const Expr *e = ref[0] >= 0 ? rcs[ref[0]].e : s->order[0].e;
    FtsMatchCache *fc = w->fts;
    if (!fts_by_rank(e, fc)) return true;
    EvalCtx *ctx = sc->ctx;
    Value q;
    if (!eval_expr(ctx, w->b, &q)) return false;
    const uint32_t *pos;
    size_t n;
    /* sc->ix: the candidates of this very MATCH (narrow_by_match) */
    if (!fts_match_topk(ctx, fc, q, sc->ix, sc->ix_n, (size_t)k, s->order[0].desc, true, &pos, &n)) {
        return ctx->err->code == NULL; /* unusable without an error: scan all candidates */
    }
    sc->ix = pos;
    sc->ix_n = n;
    note_ranked(ctx->db, k, e);
    return true;
}
