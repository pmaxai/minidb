/* `name MATCH 'query'` for one row: the row's indexed columns are
 * tokenized and the query tree (fts_query.c) is tested against them.
 * With the posting index (fts_index.c, default) the scan only visits
 * candidate rows and bm25's statistics come from the postings; with
 * MINIDB_TEXT_INDEX=scan every row is tokenized per query. */
#include "fts_match_int.h"

#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "fts_index.h"
#include "fts_query.h"
#include "keyidx.h"
#include "strbuf.h"
#include "util.h"

typedef struct TokSink {
    FtsMatchCache *fc;
    Arena *a;
} TokSink;

static void *grow(Arena *a, void *old, size_t used, size_t *cap, size_t need, size_t elem) {
    if (need <= *cap) return old;
    size_t c = *cap ? *cap * 2 : 256;
    while (c < need) c *= 2;
    void *n = arena_alloc_raw(a, c * elem);
    if (used) memcpy(n, old, used * elem);
    *cap = c;
    return n;
}

static int collect(void *ctx, const char *tok, size_t len, size_t start, size_t end) {
    (void)start;
    (void)end;
    TokSink *ts = ctx;
    FtsMatchCache *fc = ts->fc;
    fc->buf = grow(ts->a, fc->buf, fc->buf_len, &fc->buf_cap, fc->buf_len + len, 1);
    memcpy(fc->buf + fc->buf_len, tok, len);
    size_t cap = fc->tok_cap;
    fc->toff = grow(ts->a, fc->toff, fc->ntok, &cap, fc->ntok + 1, sizeof(size_t));
    fc->tlen = grow(ts->a, fc->tlen, fc->ntok, &fc->tok_cap, fc->ntok + 1, sizeof(size_t));
    fc->toff[fc->ntok] = fc->buf_len;
    fc->tlen[fc->ntok] = len;
    fc->ntok++;
    fc->buf_len += len;
    return 0;
}

static bool term_at(const FqTerm *t, const ColToks *ct, size_t i) {
    if (ct->id) return fq_term_has(t, ct->id[i]);
    if (t->prefix) return ct->len[i] >= t->len && memcmp(ct->buf + ct->off[i], t->text, t->len) == 0;
    return ct->len[i] == t->len && memcmp(ct->buf + ct->off[i], t->text, t->len) == 0;
}

static bool phrase_at(const FqPhrase *ph, const ColToks *ct, size_t s) {
    if (ph->nterms == 0 || s + (size_t)ph->nterms > ct->n) return false;
    for (int j = 0; j < ph->nterms; j++) {
        if (!term_at(&ph->terms[j], ct, s + (size_t)j)) return false;
    }
    return true;
}

/* The first s in [s, last) where the phrase starts (SIZE_MAX if none).
 * From the forward index with an exact first term: a scan for its id. */
static inline size_t phrase_find(const FqPhrase *ph, const ColToks *ct, size_t s, size_t last) {
    size_t nt = (size_t)ph->nterms;
    if (nt == 0 || ct->n < nt) return SIZE_MAX;
    if (last > ct->n - nt + 1) last = ct->n - nt + 1;
    const FqTerm *t0 = &ph->terms[0];
    if (ct->id && !t0->bits && t0->id != FQ_ID_ANY) {
        const uint32_t *id = ct->id, id0 = t0->id;
        for (; s < last; s++) {
            if (id[s] != id0) continue;
            size_t j = 1;
            while (j < nt && fq_term_has(&ph->terms[j], id[s + j])) j++;
            if (j == nt) return s;
        }
        return SIZE_MAX;
    }
    for (; s < last; s++) {
        if (phrase_at(ph, ct, s)) return s;
    }
    return SIZE_MAX;
}

/* Does the column hold the term anywhere? */
static inline bool term_in_col(const FqTerm *t, const ColToks *ct) {
    if (ct->id && !t->bits && t->id != FQ_ID_ANY) {
        for (size_t s = 0; s < ct->n; s++) {
            if (ct->id[s] == t->id) return true;
        }
        return false;
    }
    for (size_t s = 0; s < ct->n; s++) {
        if (term_at(t, ct, s)) return true;
    }
    return false;
}

/* NEAR: with M the start of the last phrase hit, every phrase i has a hit
 * starting in [M - nterms_i - near, M] (SQLite's fts5ExprNearIsMatch). */
static bool near_in(const FqNode *n, const ColToks *ct) {
    for (size_t m = 0; m < ct->n; m++) {
        bool any = false;
        for (int i = 0; i < n->nphrases && !any; i++) any = phrase_at(&n->phrases[i], ct, m);
        if (!any) continue;
        bool all = true;
        for (int i = 0; i < n->nphrases && all; i++) {
            long lo = (long)m - n->phrases[i].nterms - n->near;
            bool hit = false;
            for (long s = lo < 0 ? 0 : lo; s <= (long)m && !hit; s++) hit = phrase_at(&n->phrases[i], ct, (size_t)s);
            all = hit;
        }
        if (all) return true;
    }
    return false;
}

bool fts_node_match(const FqNode *n, const ColToks *cols, const FtsTable *f, int only) {
    switch (n->kind) {
    case FQ_AND: return fts_node_match(n->l, cols, f, only) && fts_node_match(n->r, cols, f, only);
    case FQ_OR: return fts_node_match(n->l, cols, f, only) || fts_node_match(n->r, cols, f, only);
    case FQ_NOT: return fts_node_match(n->l, cols, f, only) && !fts_node_match(n->r, cols, f, only);
    case FQ_PHRASE: break;
    }
    for (int c = 0; c < f->ncols; c++) {
        if (f->unindexed[c] || (n->cols && !n->cols[c]) || (only >= 0 && c != only)) continue;
        const ColToks *ct = &cols[c];
        if (n->nphrases > 1 || n->near >= 0) {
            if (near_in(n, ct)) return true;
            continue;
        }
        if (phrase_find(&n->phrases[0], ct, 0, n->caret ? 1 : ct->n) != SIZE_MAX) return true;
    }
    return false;
}

/* The query text q parsed into fc->q (re-parsed when the text changes). */
bool fts_ensure_query(EvalCtx *ctx, FtsMatchCache *fc, Value q) {
    if (q.type == VT_NULL) q = v_text("", 0); /* SQLite: a syntax error */
    if (q.type != VT_TEXT) q = value_to_text(ctx->arena, q);
    if (!fc->q || fc->qlen != q.n || memcmp(fc->qtext, q.u.s, q.n) != 0) {
        fc->q = fts_query_parse(ctx->arena, q.u.s, q.n, fts_match_table(fc), fc->off, ctx->err);
        if (!fc->q) return false;
        fc->qtext = arena_strndup(ctx->arena, q.u.s, q.n);
        fc->qlen = q.n;
    }
    return true;
}

FqNode *fts_match_query(EvalCtx *ctx, FtsMatchCache *fc, Value q) {
    return fts_ensure_query(ctx, fc, q) ? fc->q : NULL;
}

void fts_match_forget(FtsMatchCache *fc) {
    for (; fc; fc = fc->and_prev) {
        *fc = (FtsMatchCache){.t = fc->t, .off = fc->off, .only_col = fc->only_col, .joined = fc->joined, .and_prev = fc->and_prev};
    }
}

/* Tokenizes the row's indexed columns into fc's scratch; fc->cols[c]
 * then holds column c's tokens and fc->ntok their total. */
ColToks *fts_tokenize_row(EvalCtx *ctx, FtsMatchCache *fc, const Value *row) {
    const FtsTable *f = fts_match_table(fc)->fts;
    if (!fc->cols) fc->cols = arena_alloc(ctx->arena, sizeof(ColToks) * ((size_t)f->ncols + 1));
    ColToks *cols = fc->cols;
    fc->buf_len = fc->ntok = 0;
    TokSink ts = {fc, ctx->arena};
    for (int c = 0; c < f->ncols; c++) {
        cols[c].n = fc->ntok; /* first token for now */
        if (f->unindexed[c] || row[c].type == VT_NULL) continue;
        Value v = row[c];
        if (v.type != VT_TEXT && v.type != VT_BLOB) v = value_to_text(ctx->arena, v);
        fts_tokenize(f->tok, v.u.s, v.n, &ts, collect);
    }
    /* the scratch may have moved while growing: point the columns at it */
    for (int c = 0; c < f->ncols; c++) {
        size_t lo = cols[c].n, hi = c + 1 < f->ncols ? cols[c + 1].n : fc->ntok;
        cols[c].buf = fc->buf;
        cols[c].off = fc->toff + lo;
        cols[c].len = fc->tlen + lo;
        cols[c].id = NULL;
        cols[c].n = hi - lo;
    }
    return cols;
}

/* The query's terms as ids of index ix (once per index state). */
void fts_resolve_tree(FqNode *n, const FtsIndex *ix, Arena *a) {
    if (n->kind != FQ_PHRASE) {
        fts_resolve_tree(n->l, ix, a);
        fts_resolve_tree(n->r, ix, a);
        return;
    }
    for (int i = 0; i < n->nphrases; i++) {
        for (int j = 0; j < n->phrases[i].nterms; j++) fts_index_resolve(ix, &n->phrases[i].terms[j], a);
    }
}

/* Row r of the index's table from the forward index into fc->cols (no
 * tokenizing); fc->ntok = its tokens. The query must be resolved. */
ColToks *fts_forward_row(EvalCtx *ctx, FtsMatchCache *fc, const FtsIndex *ix, size_t r) {
    const FtsTable *f = fts_match_table(fc)->fts;
    if (!fc->cols) fc->cols = arena_alloc(ctx->arena, sizeof(ColToks) * ((size_t)f->ncols + 1));
    ColToks *cols = fc->cols;
    fc->ntok = 0;
    for (int c = 0; c < f->ncols; c++) {
        cols[c].id = fts_index_row_col(ix, r, c, &cols[c].n);
        cols[c].buf = NULL;
        fc->ntok += cols[c].n;
    }
    return cols;
}

/* The position of the stored row that a join's row is a copy of; -1: it may
 * be another one by now. */
static long stored_at(const Table *t, const Value *copy) {
    if (t->unsorted) return -1;
    const Value id = copy[t->ncols];
    const long at = id.type != VT_INT ? -1 : rowid_position(t, id.u.i);
    const Value *vals = at < 0 ? NULL : t->rows.items[at]->vals;
    for (int c = 0; c < t->ncols && vals; c++) {
        if (vals[c].type != copy[c].type || vals[c].n != copy[c].n || (vals[c].type != VT_NULL && vals[c].u.i != copy[c].u.i)) return -1;
    }
    return at;
}

/* The slot of a row in index ix, or -1: it is none of the table's stored rows. */
static long slot_of(const EvalCtx *ctx, const FtsMatchCache *fc, const FtsIndex *ix, const Value *row) {
    const Table *t = fts_match_table(fc);
    long at = t->unsorted ? -1 : rowid_position(t, ctx->rowid);
    if (at >= 0 && t->rows.items[at]->vals != row) at = -1; /* (not the row around) */
    if (at < 0 && fc->joined) {
        at = stored_at(t, row);
        if (at >= 0) row = t->rows.items[at]->vals;
    }
    return at >= 0 && fts_index_nslots(ix) == t->rows.len ? at : fts_index_row_of(ix, row); /* (no gaps: its position) */
}

/* The row's tokens for testing query q: from the forward index when the
 * row is one of the table's stored rows, else tokenized. */
static ColToks *row_toks(EvalCtx *ctx, FtsMatchCache *fc, FqNode *q, const Value *row) {
    const FtsIndex *ix = fts_index_get(fts_match_table(fc), ctx->arena);
    if (ix) {
        long r = slot_of(ctx, fc, ix, row);
        if (r >= 0) {
            fts_resolve_tree(q, ix, ctx->arena);
            return fts_forward_row(ctx, fc, ix, (size_t)r);
        }
    }
    return fts_tokenize_row(ctx, fc, row);
}

/* Does the row in slot r of ix match, if that is known without its tokens?
 * Once some rows were tested, all that match are marked. -1: not known. */
static int marked(EvalCtx *ctx, FtsMatchCache *fc, const FtsIndex *ix, size_t r) {
    enum { SOME = ROWS_FROM(64), SHARE = 256 };
    const size_t n = fts_index_nslots(ix);
    if (fc->bits_q != fc->q || fc->bits_ix != fts_index_serial(ix)) {
        fc->bits_q = fc->q;
        fc->bits_ix = fts_index_serial(ix);
        fc->bits = NULL;
        fc->tested = 0;
    }
    if (!fc->bits) {
        if (++fc->tested != SOME + n / SHARE || fc->only_col >= 0 || !fts_cands_exact(fc->q)) return -1;
        const FtsCand c = fts_index_candidates(ix, fc->q, ctx->arena);
        if (c.all) return -1;
        fc->bits = arena_alloc(ctx->arena, (n / 64 + 1) * sizeof(uint64_t));
        for (size_t i = 0; i < c.n; i++) fc->bits[c.pos[i] / 64] |= 1ull << (c.pos[i] % 64);
    }
    return r < n && (fc->bits[r / 64] >> (r % 64) & 1);
}

/* The rank of the row in slot r of ix, a match, if it is known: once some were
 * asked for, all are worked out at once from the postings (w NULL: no weights). */
static bool ranked(EvalCtx *ctx, FtsMatchCache *fc, const FtsIndex *ix, size_t r, const double *w, double *x) {
    enum { SOME = ROWS_FROM(64), SHARE = 32 };
    const size_t n = fts_index_nslots(ix), nw = sizeof *w * (size_t)fts_match_table(fc)->fts->ncols;
    if (fc->and_prev || !fc->qtext || (!fts_index_is_cold(ix) && n != fts_match_table(fc)->rows.len)) return false;
    if (fc->rank_q != fc->q || fc->rank_ix != fts_index_serial(ix)) {
        fc->rank_q = fc->q;
        fc->rank_ix = fts_index_serial(ix);
        fc->ranks = NULL;
        fc->asked = 0;
    }
    if (!fc->ranks) {
        if (++fc->asked != SOME + n / SHARE) return false;
        const FtsCand c = fts_index_candidates(ix, fc->q, ctx->arena);
        const uint32_t *at;
        const double *score;
        size_t m;
        if (c.all || !fts_match_scores(ctx, fc, v_text(fc->qtext, fc->qlen), c.pos, c.n, w, &at, &score, &m)) return false;
        fc->rank_w = w ? memcpy(arena_alloc_raw(ctx->arena, nw), w, nw) : NULL;
        fc->ranks = arena_alloc_raw(ctx->arena, sizeof(double) * (n + 1));
        for (size_t i = 0; i < n; i++) fc->ranks[i] = NAN;
        for (size_t i = 0; i < m; i++) fc->ranks[at[i]] = score[i];
    }
    if (!w != !fc->rank_w || (w && memcmp(w, fc->rank_w, nw) != 0) || r >= n || isnan(fc->ranks[r])) return false;
    *x = fc->ranks[r];
    return true;
}

bool fts_match_row(EvalCtx *ctx, FtsMatchCache *fc, const Value *row, Value q, Value *out) {
    if (!fts_ensure_query(ctx, fc, q)) return false;
    const FtsIndex *ix = fts_index_get(fts_match_table(fc), ctx->arena);
    const long r = ix ? slot_of(ctx, fc, ix, row) : -1;
    const int known = r < 0 ? -1 : marked(ctx, fc, ix, (size_t)r);
    if (known >= 0) {
        *out = v_int(known);
        return true;
    }
    if (r >= 0) fts_resolve_tree(fc->q, ix, ctx->arena);
    const ColToks *cols = r >= 0 ? fts_forward_row(ctx, fc, ix, (size_t)r) : row_toks(ctx, fc, fc->q, row);
    *out = v_int(fts_node_match(fc->q, cols, fts_match_table(fc)->fts, fc->only_col));
    return true;
}

/* bm25(t) and rank (docs/FTS.md step d), as SQLite's fts5Bm25Function:
 * phrases are numbered in query order; a phrase's hits in a row count
 * only where its node takes part in the row's match (AND: both sides,
 * OR: the sides that match, NOT: the left side), like the poslists of
 * SQLite's expression nodes; a NEAR group's hits are those its window
 * test keeps (fts5ExprNearIsMatch). */
static bool col_allowed(const FqNode *n, const FtsTable *f, int only, int c) {
    return !f->unindexed[c] && (!n->cols || n->cols[c]) && (only < 0 || c == only);
}

/* Does phrase i of n occur in the row (on its own, without NEAR)? */
static bool phrase_in_row(const FqNode *n, int i, const ColToks *cols, const FtsTable *f, int only) {
    for (int c = 0; c < f->ncols; c++) {
        if (!col_allowed(n, f, only, c)) continue;
        if (phrase_find(&n->phrases[i], &cols[c], 0, n->caret ? 1 : cols[c].n) != SIZE_MAX) return true;
    }
    return false;
}

static int count_phrases(const FqNode *n) {
    if (n->kind != FQ_PHRASE) return count_phrases(n->l) + count_phrases(n->r);
    return n->nphrases;
}

static void list_phrases(const FqNode *n, struct FqRef *out, int *k) {
    if (n->kind != FQ_PHRASE) {
        list_phrases(n->l, out, k);
        list_phrases(n->r, out, k);
        return;
    }
    for (int i = 0; i < n->nphrases; i++) out[(*k)++] = (struct FqRef){n, i};
}

/* Rows containing a phrase on its own (bm25's n_p) from the postings: a
 * one-word phrase anywhere is its posting count; otherwise the candidate
 * rows (all words present) are tokenized and tested. */
static int64_t phrase_rows(EvalCtx *ctx, FtsMatchCache *fc, const FtsIndex *ix, const struct FqRef *p) {
    const FqNode *n = p->node;
    const FqPhrase *ph = &n->phrases[p->i];
    FtsCand c = fts_index_phrase(ix, ph, ctx->arena);
    /* one word (or prefix: the union of its words' rows) anywhere: the
     * candidates are exactly the rows holding it */
    if (!c.all && ph->nterms == 1 && !n->cols && !n->caret && fc->only_col < 0) return (int64_t)c.n;
    /* the query is this phrase alone: its rows are the matches, kept for
     * fts_match_topk (which then reads only them) */
    bool keep = n == fc->q && n->nphrases == 1 && n->near < 0;
    /* two words anywhere: the pair index has exactly its rows and counts */
    const uint32_t *pp;
    const uint16_t *pt;
    size_t pn;
    if (!c.all && ph->nterms == 2 && !ph->terms[0].prefix && !ph->terms[1].prefix && !n->cols && !n->caret &&
        fc->only_col < 0 && fts_index_pair_rows(ix, ph->terms[0].id, ph->terms[1].id, &pp, &pt, &pn)) {
        if (keep && pn <= UINT32_MAX) {
            fc->hit_q = n;
            fc->hit_rows = pp;
            fc->nhit_rows = pn;
            fc->hit_tf = pt;
        }
        return (int64_t)pn;
    }
    const Table *t = fts_match_table(fc);
    size_t m = c.all ? fts_index_nslots(ix) : c.n;
    int64_t hits = 0;
    keep = keep && m <= UINT32_MAX;
    uint32_t *rows = keep ? arena_alloc_raw(ctx->arena, sizeof(uint32_t) * (m + 1)) : NULL;
    for (size_t k = 0; k < m; k++) {
        size_t r = c.all ? k : c.pos[k];
        if (c.all && !fts_index_live(ix, r)) continue;
        /* candidates are scattered rows: their offsets 32 ahead, their
         * term ids 16 ahead */
        if (k + 32 < m) fts_index_prefetch(ix, c.all ? k + 32 : c.pos[k + 32], false);
        if (k + 16 < m) fts_index_prefetch(ix, c.all ? k + 16 : c.pos[k + 16], true);
        ColToks *cols = fts_forward_row(ctx, fc, ix, r);
        if (phrase_in_row(n, p->i, cols, t->fts, fc->only_col)) {
            if (keep) rows[hits] = (uint32_t)r;
            hits++;
        }
    }
    if (keep) {
        fc->hit_q = n;
        fc->hit_rows = rows;
        fc->nhit_rows = (size_t)hits;
        fc->hit_tf = NULL;
    }
    return hits;
}

/* The phrases of fc's query, and room for what bm25 needs of each. */
static void stats_begin(EvalCtx *ctx, FtsMatchCache *fc) {
    int np = count_phrases(fc->q), k = 0;
    fc->hit_q = NULL;
    fc->phr = arena_alloc(ctx->arena, sizeof(struct FqRef) * ((size_t)np + 1));
    list_phrases(fc->q, fc->phr, &k);
    fc->nphr = np;
    fc->idf = arena_alloc(ctx->arena, sizeof(double) * ((size_t)np + 1));
    fc->freq = arena_alloc(ctx->arena, sizeof(double) * ((size_t)np + 1));
}

/* From the words in all rows, the rows, and those that hold each phrase. */
static void stats_end(FtsMatchCache *fc, int64_t ntok, int64_t nrow, const int64_t *nhit) {
    fc->avgdl = (double)ntok / (double)nrow;
    for (int j = 0; j < fc->nphr; j++) {
        /* SQLite: IDF <= 0 (a phrase in more than half the rows) is 1e-6 */
        double idf = log((nrow - nhit[j] + 0.5) / (nhit[j] + 0.5));
        fc->idf[j] = idf <= 0.0 ? 1e-6 : idf;
    }
}

/* Phrase list, rows containing each phrase (IDF) and the average row
 * size in tokens, once per query and table version. */
bool fts_bm25_stats(EvalCtx *ctx, FtsMatchCache *fc) {
    const Table *t = fts_match_table(fc);
    const FtsTable *f = t->fts;
    FtsIndex *ix = fts_index_get(t, ctx->arena);
    /* (one from the file stays the same while rows are put into the stand-in; the next one is another) */
    const uint64_t ver = ix && fts_index_is_cold(ix) ? UINT64_MAX - fts_index_serial(ix) : t->version;
    const size_t rows = ix && fts_index_is_cold(ix) ? 0 : t->rows.len;
    if (fc->st_q == fc->q && fc->st_ver == ver && fc->st_rows == rows) return true;
    stats_begin(ctx, fc);
    const int np = fc->nphr;
    int64_t *nhit = xcalloc((size_t)np + 1, sizeof(int64_t));
    int64_t ntok = 0, nrow = ix ? fts_index_nrows(ix) : (int64_t)t->rows.len;
    if (ix) {
        ntok = fts_index_tokens(ix);
        fts_resolve_tree(fc->q, ix, ctx->arena);
        for (int j = 0; j < np; j++) nhit[j] = phrase_rows(ctx, fc, ix, &fc->phr[j]);
    } else {
        for (size_t r = 0; r < t->rows.len; r++) {
            ColToks *cols = fts_tokenize_row(ctx, fc, t->rows.items[r]->vals);
            ntok += (int64_t)fc->ntok;
            for (int j = 0; j < np; j++) {
                nhit[j] += phrase_in_row(fc->phr[j].node, fc->phr[j].i, cols, f, fc->only_col);
            }
        }
    }
    stats_end(fc, ntok, nrow, nhit);
    free(nhit);
    fc->st_q = fc->q;
    fc->st_ver = ver;
    fc->st_rows = rows;
    return true;
}

/* A growable list of positions (column << 32 | token offset). */
static void pos_push(PosList *l, int64_t v) {
    if (l->n == l->cap) {
        l->cap = l->cap ? l->cap * 2 : 16;
        l->p = xrealloc(l->p, l->cap * sizeof(int64_t));
    }
    l->p[l->n++] = v;
}

#define POS_EOF INT64_MAX

/* SQLite's lookahead reader over one sorted position list. */
typedef struct Reader {
    const PosList *l;
    size_t k;
} Reader;

static int64_t rd_pos(const Reader *r) { return r->k < r->l->n ? r->l->p[r->k] : POS_EOF; }
static int64_t rd_ahead(const Reader *r) { return r->k + 1 < r->l->n ? r->l->p[r->k + 1] : POS_EOF; }
static bool rd_next(Reader *r) {
    r->k++;
    return r->k >= r->l->n;
}

/* fts5ExprNearIsMatch: out[i] = phrase i's positions that are part of a
 * NEAR match, in SQLite's order. */
static void near_trim(const FqNode *n, const PosList *in, PosList *out) {
    int np = n->nphrases;
    Reader *a = xcalloc((size_t)np, sizeof(Reader));
    int64_t *prev = xcalloc((size_t)np, sizeof(int64_t));
    for (int i = 0; i < np; i++) a[i].l = &in[i];
    for (;;) {
        int64_t imax = rd_pos(&a[0]), imin;
        bool match;
        do {
            match = true;
            for (int i = 0; i < np; i++) {
                imin = imax - n->phrases[i].nterms - n->near;
                if (rd_pos(&a[i]) < imin || rd_pos(&a[i]) > imax) {
                    match = false;
                    while (rd_pos(&a[i]) < imin) {
                        if (rd_next(&a[i])) goto done;
                    }
                    if (rd_pos(&a[i]) > imax) imax = rd_pos(&a[i]);
                }
            }
        } while (!match);
        for (int i = 0; i < np; i++) {
            int64_t p = rd_pos(&a[i]);
            if (out[i].n == 0 || p != prev[i]) {
                pos_push(&out[i], p);
                prev[i] = p;
            }
        }
        int adv = 0;
        imin = rd_ahead(&a[0]);
        for (int i = 0; i < np; i++) {
            if (rd_ahead(&a[i]) < imin) {
                imin = rd_ahead(&a[i]);
                adv = i;
            }
        }
        if (rd_next(&a[adv])) break;
    }
done:
    free(a);
    free(prev);
}

typedef struct HitCtx {
    const ColToks *cols;
    const FtsTable *f;
    int only;
    const double *w; /* weight per column */
    double *freq;    /* per phrase */
    /* highlight: instances in column inst_col as (offset << 16 | phrase),
     * sorted later; NULL = not wanted */
    int inst_col;
    PosList *inst;
} HitCtx;

/* One instance of a phrase: phrase i starts at token s of column c. */
static void hit(const HitCtx *h, int i, int c, size_t s) {
    if (h->freq) h->freq[i] += h->w[c];
    if (h->inst && c == h->inst_col) pos_push(h->inst, (int64_t)s << 16 | i);
}

/* Adds the hits of a matching phrase node (phrases first..). */
static void node_hits(const FqNode *n, const HitCtx *h, int first) {
    const FtsTable *f = h->f;
    if (n->nphrases == 1) {
        for (int c = 0; c < f->ncols; c++) {
            if (!col_allowed(n, f, h->only, c)) continue;
            const ColToks *ct = &h->cols[c];
            size_t last = n->caret ? 1 : ct->n;
            for (size_t s = phrase_find(&n->phrases[0], ct, 0, last); s != SIZE_MAX;
                 s = phrase_find(&n->phrases[0], ct, s + 1, last)) {
                hit(h, first, c, s);
            }
        }
        return;
    }
    int np = n->nphrases;
    PosList *in = xcalloc((size_t)np * 2, sizeof(PosList)), *out = in + np;
    bool all = true;
    for (int i = 0; i < np; i++) {
        for (int c = 0; c < f->ncols; c++) {
            if (!col_allowed(n, f, h->only, c)) continue;
            for (size_t s = 0; s < h->cols[c].n; s++) {
                if (phrase_at(&n->phrases[i], &h->cols[c], s)) pos_push(&in[i], (int64_t)c << 32 | (int64_t)s);
            }
        }
        all = all && in[i].n > 0;
    }
    if (all) near_trim(n, in, out);
    for (int i = 0; i < np; i++) {
        for (size_t j = 0; j < out[i].n; j++) hit(h, first + i, (int)(out[i].p[j] >> 32), (size_t)(out[i].p[j] & 0xffffffff));
        free(in[i].p);
        free(out[i].p);
    }
    free(in);
}

/* Is node n positioned on the row in SQLite's iteration ("stops" there,
 * matching or not)? A phrase node stops where all its terms occur in
 * some indexed column (column filters and NEAR are tested afterwards). */
static bool node_stops(const FqNode *n, const HitCtx *h) {
    switch (n->kind) {
    case FQ_AND: return node_stops(n->l, h) && node_stops(n->r, h);
    case FQ_OR: return node_stops(n->l, h) || node_stops(n->r, h);
    case FQ_NOT: return node_stops(n->l, h) && !fts_node_match(n->r, h->cols, h->f, h->only);
    case FQ_PHRASE: break;
    }
    const FtsTable *f = h->f;
    for (int i = 0; i < n->nphrases; i++) {
        const FqPhrase *ph = &n->phrases[i];
        if (ph->nterms == 0) return false;
        for (int j = 0; j < ph->nterms; j++) {
            bool found = false;
            for (int c = 0; c < f->ncols && !found; c++) {
                if (!f->unindexed[c]) found = term_in_col(&ph->terms[j], &h->cols[c]);
            }
            if (!found) return false;
        }
    }
    return true;
}

/* Walks the whole tree (to number the phrases); at = n is positioned on
 * the row and its positions are not cleared (SQLite reads a phrase's
 * positions whenever its node sits on the current row): an AND that
 * does not match clears its subtree; an OR's sides and a NOT's right
 * side sit on the row when they stop there. */
static void tree_hits(const FqNode *n, bool at, const HitCtx *h, int *next) {
    switch (n->kind) {
    case FQ_AND: {
        bool live = at && fts_node_match(n, h->cols, h->f, h->only);
        tree_hits(n->l, live, h, next);
        tree_hits(n->r, live, h, next);
        return;
    }
    case FQ_OR:
        tree_hits(n->l, at && node_stops(n->l, h), h, next);
        tree_hits(n->r, at && node_stops(n->r, h), h, next);
        return;
    case FQ_NOT:
        tree_hits(n->l, at, h, next);
        tree_hits(n->r, at && node_stops(n->r, h), h, next);
        return;
    case FQ_PHRASE: break;
    }
    if (at && fts_node_match(n, h->cols, h->f, h->only)) node_hits(n, h, *next);
    *next += n->nphrases;
}

/* SQLite's fts5Bm25Function for a row whose tokens are cols (fc->ntok
 * of them), with column weights w; matched: the row matches fc->q. The
 * same operations in the same order, so scores are bit-equal. */
double fts_bm25_row(FtsMatchCache *fc, const ColToks *cols, const double *w, bool matched) {
    double D = (double)fc->ntok;
    for (int j = 0; j < fc->nphr; j++) fc->freq[j] = 0.0;
    HitCtx h = {cols, fts_match_table(fc)->fts, fc->only_col, w, fc->freq, -1, NULL};
    int next = 0;
    tree_hits(fc->q, matched, &h, &next);
    const double k1 = 1.2, b = 0.75;
    double score = 0.0;
    for (int i = 0; i < fc->nphr; i++) {
        double fr = fc->freq[i];
        score += fc->idf[i] * ((fr * (k1 + 1.0)) / (fr + k1 * (1 - b + b * D / fc->avgdl)));
    }
    return -1.0 * score;
}

/* A weight argument as sqlite3_value_double. */
static double weight_value(Value v) {
    if (v.type == VT_TEXT || v.type == VT_BLOB) {
        bool whole;
        v = text_to_number(v.u.s, v.n, &whole);
    }
    return value_as_real(v);
}

bool fts_weights(EvalCtx *ctx, const Expr *e, const FtsTable *f, const double **out) {
    *out = e->fts_fn == FTS_FN_RANK ? e->fts_w : NULL;
    if (e->fts_fn != FTS_FN_BM25 || e->nargs < 2) return true;
    double *w = arena_alloc(ctx->arena, sizeof(double) * ((size_t)f->ncols + 1));
    bool plain = true;
    for (int c = 0; c < f->ncols; c++) {
        w[c] = 1.0;
        if (c + 1 >= e->nargs) continue;
        Value v;
        if (!eval_expr(ctx, e->args[c + 1], &v)) return false;
        w[c] = weight_value(v);
        plain &= w[c] == 1.0;
    }
    if (!plain) *out = w;
    return true;
}

/* Where the phrases of fc's query occur in column col of the row whose
 * tokens are cols: offset << 16 | phrase, sorted. */
void fts_instances(FtsMatchCache *fc, const ColToks *cols, int col, PosList *inst) {
    const FtsTable *f = fts_match_table(fc)->fts;
    HitCtx h = {cols, f, fc->only_col, NULL, NULL, col, inst};
    int next = 0;
    tree_hits(fc->q, fts_node_match(fc->q, cols, f, fc->only_col), &h, &next);
    ints_sort(inst->p, inst->n);
}

/* Tokens of each phrase of fc's query (statement arena). */
int *fts_phrase_sizes(EvalCtx *ctx, const FtsMatchCache *fc, int *nphrases) {
    int np = count_phrases(fc->q), k = 0;
    struct FqRef *refs = arena_alloc(ctx->arena, sizeof *refs * ((size_t)np + 1));
    int *size = arena_alloc(ctx->arena, sizeof *size * ((size_t)np + 1));
    list_phrases(fc->q, refs, &k);
    for (int j = 0; j < np; j++) size[j] = refs[j].node->phrases[refs[j].i].nterms;
    *nphrases = np;
    return size;
}

/* The query of fc's MATCH ANDed with those of earlier MATCHes on the
 * same table (as SQLite combines them), or fc->q alone. */
struct FtsComb {
    FqNode node; /* AND(l, r) */
};

/* A copy of n whose phrases match only in column col (and in their own
 * column filter): `col MATCH q` as the tree `col : (q)`. */
/* fc's query with its `col MATCH` column baked in (cached per query). */
static FqNode *baked(EvalCtx *ctx, FtsMatchCache *fc) {
    if (fc->only_col < 0 || !fc->q) return fc->q;
    if (!fc->qcol || fc->qcol_src != fc->q) {
        fc->qcol = fts_query_restrict(ctx->arena, fc->q, fts_match_table(fc)->fts->ncols, fc->only_col);
        fc->qcol_src = fc->q;
    }
    return fc->qcol;
}

/* With earlier MATCHes: their AND, column filters baked into each side
 * (evaluated with only_col = -1). */
static FqNode *aux_query(EvalCtx *ctx, FtsMatchCache *fc) {
    FqNode *r = baked(ctx, fc);
    if (!fc->q || !fc->and_prev) return r;
    FqNode *l = aux_query(ctx, fc->and_prev);
    if (!l) return r;
    /* a new node when either query changed (bm25 caches by node) */
    if (!fc->comb || fc->comb->node.l != l || fc->comb->node.r != r) {
        struct FtsComb *c = arena_alloc(ctx->arena, sizeof *c);
        memset(c, 0, sizeof *c);
        c->node.kind = FQ_AND;
        c->node.l = l;
        c->node.r = r;
        c->node.near = -1;
        fc->comb = c;
    }
    return &fc->comb->node;
}

static bool aux_eval(EvalCtx *ctx, const Expr *e, FtsMatchCache *fc, Value *out);

bool fts_aux_eval(EvalCtx *ctx, const Expr *e, Value *out) {
    const char *fname = e->fts_fn == FTS_FN_RANK ? "rank" : e->name;
    if (!ctx->row || !e->fts_slot) {
        return db_error(ctx->err, "syntax_error", e->off, "unable to use function %s in the requested context", fname);
    }
    FtsMatchCache *fc = *e->fts_slot;
    if (!fc || !fc->and_prev) return aux_eval(ctx, e, fc, out);
    FqNode *own = fc->q;
    int own_col = fc->only_col;
    fc->q = aux_query(ctx, fc);
    fc->only_col = -1; /* baked into the combined tree */
    bool ok = aux_eval(ctx, e, fc, out);
    fc->q = own;
    fc->only_col = own_col;
    return ok;
}

static bool aux_eval(EvalCtx *ctx, const Expr *e, FtsMatchCache *fc, Value *out) {
    if (e->fts_fn == FTS_FN_HIGHLIGHT) return fts_highlight(ctx, e, fc, out);
    if (e->fts_fn == FTS_FN_SNIPPET) return fts_snippet(ctx, e, fc, out);
    const bool none = e->fts_join && ctx->row[e->col + e->fts_table->ncols].type == VT_NULL; /* (a LEFT JOIN's row of NULLs) */
    if (!fc || !fc->q || none) { /* no MATCH: SQLite's rank is NULL, bm25 -0.0 (and an error for no row) */
        *out = e->fts_fn == FTS_FN_RANK || none ? v_null() : v_real(-0.0);
        return true;
    }
    const FtsTable *f = fts_match_table(fc)->fts;
    const double *w;
    if (!fts_weights(ctx, e, f, &w)) return false;
    const Value *row = ctx->row + e->col;
    const FtsIndex *ix = fts_index_get(fts_match_table(fc), ctx->arena);
    const long r = ix ? slot_of(ctx, fc, ix, row) : -1;
    double known;
    if (r >= 0 && ranked(ctx, fc, ix, (size_t)r, w, &known)) {
        *out = v_real(known);
        return true;
    }
    if (!w) {
        double *ones = arena_alloc(ctx->arena, sizeof(double) * ((size_t)f->ncols + 1));
        for (int c = 0; c < f->ncols; c++) ones[c] = 1.0;
        w = ones;
    }
    if (!fts_bm25_stats(ctx, fc)) return false;
    if (r >= 0) fts_resolve_tree(fc->q, ix, ctx->arena);
    ColToks *cols = r >= 0 ? fts_forward_row(ctx, fc, ix, (size_t)r) : fts_tokenize_row(ctx, fc, row);
    *out = v_real(fts_bm25_row(fc, cols, w, fts_node_match(fc->q, cols, f, fc->only_col)));
    return true;
}

void fts_first_stats(EvalCtx *ctx, FtsMatchCache *fc, const FtsIndex *ix, int64_t nhit) {
    stats_begin(ctx, fc);
    int64_t *all = arena_alloc(ctx->arena, sizeof *all * ((size_t)fc->nphr + 1));
    all[0] = nhit;
    stats_end(fc, fts_index_tokens(ix), fts_index_nrows(ix), all);
    fc->st_q = fc->q;
    fc->st_ver = fts_match_table(fc)->version;
    fc->st_rows = fts_match_table(fc)->rows.len;
}
