/* `name MATCH 'query'` for one row: the row's indexed columns are
 * tokenized and the query tree (fts_query.c) is tested against them.
 * With the posting index (fts_index.c, default) the scan only visits
 * candidate rows and bm25's statistics come from the postings; with
 * MINIDB_TEXT_INDEX=scan every row is tokenized per query. */
#include "fts_match.h"

#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "fts_index.h"
#include "fts_query.h"
#include "strbuf.h"
#include "util.h"

/* One column's tokens: token i is id[i] (term ids of the posting index's
 * forward index) or, when id is NULL, the text buf + off[i], len[i]
 * bytes (tokenized for this row). */
typedef struct ColToks {
    const char *buf;
    const size_t *off, *len;
    const uint32_t *id;
    size_t n;
} ColToks;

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

static bool node_match(const FqNode *n, const ColToks *cols, const FtsTable *f, int only) {
    switch (n->kind) {
    case FQ_AND: return node_match(n->l, cols, f, only) && node_match(n->r, cols, f, only);
    case FQ_OR: return node_match(n->l, cols, f, only) || node_match(n->r, cols, f, only);
    case FQ_NOT: return node_match(n->l, cols, f, only) && !node_match(n->r, cols, f, only);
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
static bool ensure_query(EvalCtx *ctx, FtsMatchCache *fc, Value q) {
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
    return ensure_query(ctx, fc, q) ? fc->q : NULL;
}

/* Tokenizes the row's indexed columns into fc's scratch; fc->cols[c]
 * then holds column c's tokens and fc->ntok their total. */
static ColToks *tokenize_row(EvalCtx *ctx, FtsMatchCache *fc, const Value *row) {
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
static void resolve_tree(FqNode *n, const FtsIndex *ix, Arena *a) {
    if (n->kind != FQ_PHRASE) {
        resolve_tree(n->l, ix, a);
        resolve_tree(n->r, ix, a);
        return;
    }
    for (int i = 0; i < n->nphrases; i++) {
        for (int j = 0; j < n->phrases[i].nterms; j++) fts_index_resolve(ix, &n->phrases[i].terms[j], a);
    }
}

/* Row r of the index's table from the forward index into fc->cols (no
 * tokenizing); fc->ntok = its tokens. The query must be resolved. */
static ColToks *forward_row(EvalCtx *ctx, FtsMatchCache *fc, const FtsIndex *ix, size_t r) {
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

/* The row's tokens for testing query q: from the forward index when the
 * row is one of the table's stored rows (not a copy, e.g. in a join),
 * else tokenized. */
static ColToks *row_toks(EvalCtx *ctx, FtsMatchCache *fc, FqNode *q, const Value *row) {
    const FtsIndex *ix = fts_index_get(fts_match_table(fc), ctx->arena);
    if (ix) {
        long r = fts_index_row_of(ix, row);
        if (r >= 0) {
            resolve_tree(q, ix, ctx->arena);
            return forward_row(ctx, fc, ix, (size_t)r);
        }
    }
    return tokenize_row(ctx, fc, row);
}

bool fts_match_row(EvalCtx *ctx, FtsMatchCache *fc, const Value *row, Value q, Value *out) {
    if (!ensure_query(ctx, fc, q)) return false;
    ColToks *cols = row_toks(ctx, fc, fc->q, row);
    *out = v_int(node_match(fc->q, cols, fts_match_table(fc)->fts, fc->only_col));
    return true;
}

/* bm25(t) and rank (docs/FTS.md step d), as SQLite's fts5Bm25Function:
 * phrases are numbered in query order; a phrase's hits in a row count
 * only where its node takes part in the row's match (AND: both sides,
 * OR: the sides that match, NOT: the left side), like the poslists of
 * SQLite's expression nodes; a NEAR group's hits are those its window
 * test keeps (fts5ExprNearIsMatch). */
struct FqRef {
    const FqNode *node;
    int i; /* phrase i of node */
};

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
        ColToks *cols = forward_row(ctx, fc, ix, r);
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

/* Phrase list, rows containing each phrase (IDF) and the average row
 * size in tokens, once per query and table version. */
static bool bm25_stats(EvalCtx *ctx, FtsMatchCache *fc) {
    const Table *t = fts_match_table(fc);
    const FtsTable *f = t->fts;
    FtsIndex *ix = fts_index_get(t, ctx->arena);
    /* (one from the file stays the same while rows are put into the stand-in) */
    const uint64_t ver = ix && fts_index_is_cold(ix) ? UINT64_MAX : t->version;
    const size_t rows = ix && fts_index_is_cold(ix) ? 0 : t->rows.len;
    if (fc->st_q == fc->q && fc->st_ver == ver && fc->st_rows == rows) return true;
    int np = count_phrases(fc->q), k = 0;
    fc->hit_q = NULL;
    fc->phr = arena_alloc(ctx->arena, sizeof(struct FqRef) * ((size_t)np + 1));
    list_phrases(fc->q, fc->phr, &k);
    fc->nphr = np;
    fc->idf = arena_alloc(ctx->arena, sizeof(double) * ((size_t)np + 1));
    fc->freq = arena_alloc(ctx->arena, sizeof(double) * ((size_t)np + 1));
    int64_t *nhit = xcalloc((size_t)np + 1, sizeof(int64_t));
    int64_t ntok = 0, nrow = ix ? fts_index_nrows(ix) : (int64_t)t->rows.len;
    if (ix) {
        ntok = fts_index_tokens(ix);
        resolve_tree(fc->q, ix, ctx->arena);
        for (int j = 0; j < np; j++) nhit[j] = phrase_rows(ctx, fc, ix, &fc->phr[j]);
    } else {
        for (size_t r = 0; r < t->rows.len; r++) {
            ColToks *cols = tokenize_row(ctx, fc, t->rows.items[r]->vals);
            ntok += (int64_t)fc->ntok;
            for (int j = 0; j < np; j++) {
                nhit[j] += phrase_in_row(fc->phr[j].node, fc->phr[j].i, cols, f, fc->only_col);
            }
        }
    }
    fc->avgdl = (double)ntok / (double)nrow;
    for (int j = 0; j < np; j++) {
        /* SQLite: IDF <= 0 (a phrase in more than half the rows) is 1e-6 */
        double idf = log((nrow - nhit[j] + 0.5) / (nhit[j] + 0.5));
        fc->idf[j] = idf <= 0.0 ? 1e-6 : idf;
    }
    free(nhit);
    fc->st_q = fc->q;
    fc->st_ver = ver;
    fc->st_rows = rows;
    return true;
}

/* A growable list of positions (column << 32 | token offset). */
typedef struct PosList {
    int64_t *p;
    size_t n, cap;
} PosList;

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
    case FQ_NOT: return node_stops(n->l, h) && !node_match(n->r, h->cols, h->f, h->only);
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

/* A NEAR group positioned on the row without matching: as SQLite's
 * fts5ExprNearTest, phrases are tested in order (with a column filter or
 * several terms: their positions in the allowed columns; else all their
 * positions) up to the first that fails; the ones before it keep their
 * positions, which bm25 counts. (Phrases after it keep positions from an
 * earlier row in SQLite; they count nothing here.) */
static void node_partial(const FqNode *n, const HitCtx *h, int first) {
    const FtsTable *f = h->f;
    if (n->nphrases < 2) return;
    bool colset = n->cols || h->only >= 0;
    int fail = -1;
    for (int i = 0; i < n->nphrases && fail < 0; i++) {
        bool any = false;
        for (int c = 0; c < f->ncols && !any; c++) {
            if (colset ? !col_allowed(n, f, h->only, c) : f->unindexed[c]) continue;
            for (size_t s = 0; s < h->cols[c].n && !any; s++) any = phrase_at(&n->phrases[i], &h->cols[c], s);
        }
        if (!any) fail = i;
    }
    for (int i = 0; i < fail; i++) {
        for (int c = 0; c < f->ncols; c++) {
            if (colset ? !col_allowed(n, f, h->only, c) : f->unindexed[c]) continue;
            for (size_t s = 0; s < h->cols[c].n; s++) {
                if (phrase_at(&n->phrases[i], &h->cols[c], s)) hit(h, first + i, c, s);
            }
        }
    }
}

/* Walks the whole tree (to number the phrases); at = n is positioned on
 * the row and its positions are not cleared (SQLite reads a phrase's
 * positions whenever its node sits on the current row): an AND that
 * does not match clears its subtree; an OR's sides and a NOT's right
 * side sit on the row when they stop there. */
static void tree_hits(const FqNode *n, bool at, const HitCtx *h, int *next) {
    switch (n->kind) {
    case FQ_AND: {
        bool live = at && node_match(n, h->cols, h->f, h->only);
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
    if (at) {
        if (node_match(n, h->cols, h->f, h->only)) node_hits(n, h, *next);
        else node_partial(n, h, *next);
    }
    *next += n->nphrases;
}

/* SQLite's fts5Bm25Function for a row whose tokens are cols (fc->ntok
 * of them), with column weights w; matched: the row matches fc->q. The
 * same operations in the same order, so scores are bit-equal. */
static double bm25_row(FtsMatchCache *fc, const ColToks *cols, const double *w, bool matched) {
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

/* highlight(): SQLite's fts5CInstIter (overlapping instances of the
 * column merge into one range) and fts5HighlightCb. */
typedef struct HlCtx {
    const char *in;
    size_t nin;
    Value open, close;
    StrBuf out;
    long ipos, off;
    bool is_open;
    const int64_t *inst; /* offset << 16 | phrase, sorted */
    size_t ninst, k;
    const int *psize;    /* tokens per phrase */
    long start, end;     /* current range, -1 = none */
} HlCtx;

static void hl_next(HlCtx *p) {
    p->start = p->end = -1;
    for (; p->k < p->ninst; p->k++) {
        long io = (long)(p->inst[p->k] >> 16);
        long iend = io - 1 + p->psize[p->inst[p->k] & 0xffff];
        if (p->start < 0) {
            p->start = io;
            p->end = iend;
        } else if (io <= p->end) {
            if (iend > p->end) p->end = iend;
        } else {
            break;
        }
    }
}

static void hl_put(HlCtx *p, Value v) {
    if (v.type != VT_NULL) sb_append(&p->out, v.u.s, v.n);
}

static int hl_token(void *ctx, const char *tok, size_t len, size_t s, size_t e) {
    (void)tok;
    (void)len;
    HlCtx *p = ctx;
    long ipos = p->ipos++, start = (long)s, end = (long)e;
    if (p->is_open && (ipos <= p->start || p->start < 0) && start > p->off) {
        hl_put(p, p->close);
        p->is_open = false;
    }
    if (ipos == p->start && !p->is_open) {
        sb_append(&p->out, p->in + p->off, (size_t)(start - p->off));
        hl_put(p, p->open);
        p->off = start;
        p->is_open = true;
    }
    if (ipos == p->end) {
        if (!p->is_open) {
            hl_put(p, p->open);
            p->is_open = true;
        }
        sb_append(&p->out, p->in + p->off, (size_t)(end - p->off));
        p->off = end;
        hl_next(p);
    }
    return 0;
}

static int cmp_i64(const void *a, const void *b) {
    int64_t x = *(const int64_t *)a, y = *(const int64_t *)b;
    return x < y ? -1 : x > y;
}

static bool highlight_eval(EvalCtx *ctx, const Expr *e, FtsMatchCache *fc, Value *out) {
    const Value *row = ctx->row + e->col;
    Value a[3];
    for (int i = 0; i < 3; i++) {
        if (!eval_expr(ctx, e->args[i + 1], &a[i])) return false;
        if (i && a[i].type != VT_NULL && a[i].type != VT_TEXT) a[i] = value_to_text(ctx->arena, a[i]);
    }
    int64_t icol = value_as_int(a[0]);
    const FtsTable *ft = e->fts_table->fts;
    int ncols = ft->ncols;
    if (icol < 0 || icol >= ncols) {
        *out = v_text("", 0);
        return true;
    }
    Value v = row[icol];
    if (v.type == VT_NULL) {
        *out = v_null();
        return true;
    }
    if (v.type != VT_TEXT && v.type != VT_BLOB) v = value_to_text(ctx->arena, v);
    PosList inst = {0};
    int *psize = NULL;
    if (fc && fc->q) {
        const FtsTable *f = fts_match_table(fc)->fts;
        ColToks *cols = tokenize_row(ctx, fc, row);
        HitCtx h = {cols, f, fc->only_col, NULL, NULL, (int)icol, &inst};
        int next = 0;
        tree_hits(fc->q, node_match(fc->q, cols, f, fc->only_col), &h, &next);
        int np = count_phrases(fc->q), k = 0;
        struct FqRef *refs = xcalloc((size_t)np + 1, sizeof *refs);
        psize = xcalloc((size_t)np + 1, sizeof(int));
        list_phrases(fc->q, refs, &k);
        for (int j = 0; j < np; j++) psize[j] = refs[j].node->phrases[refs[j].i].nterms;
        free(refs);
        if (inst.n) qsort(inst.p, inst.n, sizeof(int64_t), cmp_i64);
    }
    HlCtx p = {.in = v.u.s, .nin = v.n, .open = a[1], .close = a[2], .inst = inst.p, .ninst = inst.n, .psize = psize};
    sb_init(&p.out);
    hl_next(&p);
    fts_tokenize(ft->tok, v.u.s, v.n, &p, hl_token);
    if (p.is_open) hl_put(&p, p.close);
    sb_append(&p.out, p.in + p.off, p.nin - (size_t)p.off);
    *out = value_copy(ctx->arena, v_text(p.out.buf ? p.out.buf : "", (uint32_t)p.out.len));
    sb_free(&p.out);
    free(inst.p);
    free(psize);
    return true;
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
    if (e->fts_fn == FTS_FN_HIGHLIGHT) return highlight_eval(ctx, e, fc, out);
    if (!fc || !fc->q) { /* no MATCH: SQLite's rank is NULL, bm25 -0.0 */
        *out = e->fts_fn == FTS_FN_RANK ? v_null() : v_real(-0.0);
        return true;
    }
    const FtsTable *f = fts_match_table(fc)->fts;
    double *w = arena_alloc(ctx->arena, sizeof(double) * ((size_t)f->ncols + 1));
    for (int c = 0; c < f->ncols; c++) {
        w[c] = 1.0;
        if (e->fts_fn != FTS_FN_BM25 || c + 1 >= e->nargs) continue;
        Value v;
        if (!eval_expr(ctx, e->args[c + 1], &v)) return false;
        w[c] = weight_value(v);
    }
    if (!bm25_stats(ctx, fc)) return false;
    ColToks *cols = row_toks(ctx, fc, fc->q, ctx->row + e->col);
    *out = v_real(bm25_row(fc, cols, w, node_match(fc->q, cols, f, fc->only_col)));
    return true;
}

typedef struct Scored {
    double s;
    uint32_t r;
} Scored;

/* Max-heap of the k smallest scores seen: h[0] is the k-th smallest. */
static void heap_down(double *h, size_t n, size_t i) {
    for (;;) {
        size_t l = 2 * i + 1, m = i;
        if (l < n && h[l] > h[m]) m = l;
        if (l + 1 < n && h[l + 1] > h[m]) m = l + 1;
        if (m == i) return;
        double t = h[i];
        h[i] = h[m];
        h[m] = t;
        i = m;
    }
}

/* A tree whose inner nodes are all of kind k, over single phrases. */
static bool flat_tree(const FqNode *n, FqKind k) {
    if (n->kind == FQ_PHRASE) return n->nphrases == 1 && n->near < 0;
    return n->kind == k && flat_tree(n->l, k) && flat_tree(n->r, k);
}

/* The k smallest scores so far (h[0] the k-th once full) and, in
 * candidate order, every row whose score was at most the k-th smallest
 * when it came: a superset of what the final cut keeps (ties with the
 * k-th included), without storing every score. */
typedef struct TopK {
    double *h;
    size_t k, nh;
    Scored *all;
    size_t m;
} TopK;

static inline void topk_add(TopK *t, double s, uint32_t r) {
    if (t->k == 0) return;
    if (t->nh < t->k) {
        size_t i = t->nh++;
        t->h[i] = s;
        while (i > 0 && t->h[(i - 1) / 2] < t->h[i]) {
            double x = t->h[i];
            t->h[i] = t->h[(i - 1) / 2];
            t->h[(i - 1) / 2] = x;
            i = (i - 1) / 2;
        }
    } else if (s > t->h[0]) {
        return;
    } else if (s < t->h[0]) {
        t->h[0] = s;
        heap_down(t->h, t->k, 0);
    }
    t->all[t->m++] = (Scored){s, r};
}

/* A bag of terms (fts_cands_exact) on a row whose term counts are tf
 * (phrases in tree order): tree_hits' rule of which phrases count, with
 * "matches" and "stops" both meaning "its terms are there". */
static bool bag_match(const FqNode *n, const double *tf, int *next) {
    switch (n->kind) {
    case FQ_AND: {
        bool l = bag_match(n->l, tf, next);
        return bag_match(n->r, tf, next) && l;
    }
    case FQ_OR: {
        bool l = bag_match(n->l, tf, next);
        return bag_match(n->r, tf, next) || l;
    }
    case FQ_NOT: {
        bool l = bag_match(n->l, tf, next);
        return !bag_match(n->r, tf, next) && l;
    }
    case FQ_PHRASE: break;
    }
    return tf[(*next)++] > 0;
}

static void bag_hits(const FqNode *n, bool at, const double *tf, double *freq, int *next) {
    int k = *next;
    switch (n->kind) {
    case FQ_AND: {
        bool live = at && bag_match(n, tf, &k);
        bag_hits(n->l, live, tf, freq, next);
        bag_hits(n->r, live, tf, freq, next);
        return;
    }
    case FQ_OR:
    case FQ_NOT: {
        bool lm = bag_match(n->l, tf, &k), rm = bag_match(n->r, tf, &k);
        bag_hits(n->l, n->kind == FQ_OR ? at && lm : at, tf, freq, next);
        bag_hits(n->r, at && rm, tf, freq, next);
        return;
    }
    case FQ_PHRASE: break;
    }
    if (at && tf[*next] > 0) freq[*next] = tf[*next];
    (*next)++;
}

/* bm25_row for a bag of terms: the terms counted in one pass over the
 * row's token ids (instead of one search per phrase and column); the same
 * frequencies (each instance adds weight 1), the same arithmetic. */
static double bm25_bag(FtsMatchCache *fc, const ColToks *cols, const FqTerm *const *terms, double *tf) {
    const FtsTable *f = fts_match_table(fc)->fts;
    int np = fc->nphr;
    for (int j = 0; j < np; j++) tf[j] = 0.0;
    for (int c = 0; c < f->ncols; c++) {
        if (f->unindexed[c]) continue;
        for (size_t s = 0; s < cols[c].n; s++) {
            uint32_t id = cols[c].id[s];
            for (int j = 0; j < np; j++) tf[j] += fq_term_has(terms[j], id);
        }
    }
    for (int j = 0; j < np; j++) fc->freq[j] = 0.0;
    int next = 0;
    bag_hits(fc->q, true, tf, fc->freq, &next);
    double D = (double)fc->ntok;
    const double k1 = 1.2, b = 0.75;
    double score = 0.0;
    for (int i = 0; i < np; i++) {
        double fr = fc->freq[i];
        score += fc->idf[i] * ((fr * (k1 + 1.0)) / (fr + k1 * (1 - b + b * D / fc->avgdl)));
    }
    return -1.0 * score;
}

/* tfm[j·n + i]: how often phrase j's term occurs in candidate i, from
 * the postings' counts (a prefix: all its terms), without reading rows.
 * False when the counts are not usable. */
static bool bag_counts(const FtsIndex *ix, const FqTerm *const *terms, int np, const uint32_t *cand, size_t n,
                       double *tfm, Arena *a) {
    if (!fts_index_has_tf(ix)) return false;
    const size_t nrows = fts_index_nslots(ix);
    memset(tfm, 0, sizeof(double) * (size_t)np * n);
    size_t lg = 1;
    while (lg < 63 && ((size_t)1 << lg) < n) lg++;
    uint32_t *at = NULL; /* row → candidate index + 1 (for prefixes of several words) */
    for (int j = 0; j < np; j++) {
        const FqTerm *t = terms[j];
        double *row = tfm + (size_t)j * n;
        if (t->id == FQ_ID_ANY) return false;
        uint32_t nb = t->bits ? t->nbits : 1;
        size_t nw = 0;
        for (uint32_t w = 0; t->bits && w < (nb + 63) / 64; w++) nw += (size_t)__builtin_popcountll(t->bits[w]);
        if (nw > 4 && n <= UINT32_MAX - 1) {
            /* many words: one lookup per posting instead of a merge with
             * all candidates per word */
            if (!at) {
                at = arena_alloc(a, sizeof *at * (nrows + 1));
                for (size_t i = 0; i < n; i++) {
                    if (cand[i] < nrows) at[cand[i]] = (uint32_t)i + 1;
                }
            }
            for (uint32_t w = 0; w < (nb + 63) / 64; w++) {
                uint64_t bits = t->bits[w];
                while (bits) {
                    uint32_t id = w * 64 + (uint32_t)__builtin_ctzll(bits);
                    bits &= bits - 1;
                    if (id == FQ_ID_NONE) continue;
                    const uint32_t *pos;
                    const uint16_t *tf;
                    size_t m = fts_index_term_rows(ix, id, &pos, &tf);
                    for (size_t e = 0; e < m; e++) {
                        uint32_t c = pos[e] < nrows ? at[pos[e]] : 0;
                        if (c) row[c - 1] += tf[e];
                    }
                }
            }
            continue;
        }
        for (uint32_t w = 0; w < (nb + 63) / 64; w++) {
            uint64_t bits = t->bits ? t->bits[w] : 1;
            while (bits) {
                uint32_t id = t->bits ? w * 64 + (uint32_t)__builtin_ctzll(bits) : t->id;
                bits &= bits - 1;
                if (id == FQ_ID_NONE) continue;
                const uint32_t *pos;
                const uint16_t *tf;
                size_t m = fts_index_term_rows(ix, id, &pos, &tf);
                if (m * lg < m + n) { /* few rows: find each among the candidates */
                    for (size_t e = 0; e < m; e++) {
                        size_t lo = 0, hi = n;
                        while (lo < hi) {
                            size_t mid = (lo + hi) / 2;
                            if (cand[mid] < pos[e]) lo = mid + 1;
                            else hi = mid;
                        }
                        if (lo < n && cand[lo] == pos[e]) row[lo] += tf[e];
                    }
                } else { /* merge */
                    size_t e = 0;
                    for (size_t i = 0; i < n && e < m; i++) {
                        while (e < m && pos[e] < cand[i]) e++;
                        if (e < m && pos[e] == cand[i]) row[i] += tf[e];
                    }
                }
            }
        }
    }
    return true;
}

bool fts_match_topk(EvalCtx *ctx, FtsMatchCache *fc, Value q, const uint32_t *pos, size_t n, size_t k, bool desc,
                    bool cands_exact, const uint32_t **out, size_t *nout) {
    if (!ensure_query(ctx, fc, q)) return false;
    const FtsIndex *ix = fts_index_get(fts_match_table(fc), ctx->arena);
    if (!ix || !bm25_stats(ctx, fc)) return false;
    resolve_tree(fc->q, ix, ctx->arena);
    pos = fts_index_slots(ix, pos, n, ctx->arena);
    const FtsTable *f = fts_match_table(fc)->fts;
    double *w = arena_alloc(ctx->arena, sizeof(double) * ((size_t)f->ncols + 1));
    for (int c = 0; c < f->ncols; c++) w[c] = 1.0;
    size_t kk = k < n ? k : n; /* (LIMIT may be near INT64_MAX: at most n rows anyway) */
    TopK tk = {arena_alloc_raw(ctx->arena, sizeof(double) * (kk + 1)), kk, 0,
               arena_alloc_raw(ctx->arena, sizeof(Scored) * (n + 1)), 0};
    /* pos are this query's candidates: for a bag of terms every one
     * matches, so only its score is needed */
    bool exact = cands_exact && fc->only_col < 0 && fts_cands_exact(fc->q);
    const FqTerm **terms = NULL;
    double *tf = NULL;
    if (exact) { /* every candidate matches: scored by bm25_bag */
        terms = arena_alloc(ctx->arena, sizeof *terms * ((size_t)fc->nphr + 1));
        tf = arena_alloc(ctx->arena, sizeof *tf * ((size_t)fc->nphr + 1));
        for (int j = 0; j < fc->nphr; j++) terms[j] = &fc->phr[j].node->phrases[fc->phr[j].i].terms[0];
    }
    double *tfm = exact ? arena_alloc_raw(ctx->arena, sizeof(double) * ((size_t)fc->nphr * n + 1)) : NULL;
    if (exact && bag_counts(ix, terms, fc->nphr, pos, n, tfm, ctx->arena)) {
        /* counts from the postings, row lengths from the forward index:
         * bm25_bag's arithmetic without reading the rows' tokens */
        const double k1 = 1.2, b = 0.75;
        /* one word (or prefix), or one NOT another: only the first phrase
         * has hits in a matching row (bag_hits would give freq = its count,
         * 0 for the NOT side), so the score is that one term (same
         * arithmetic, same order: bit-identical) */
        const FqNode *qr = fc->q;
        bool one = (qr->kind == FQ_PHRASE && fc->nphr == 1) ||
                   (qr->kind == FQ_NOT && qr->l->kind == FQ_PHRASE && qr->r->kind == FQ_PHRASE && fc->nphr == 2 &&
                    qr->l->nphrases == 1 && fc->phr[0].node == qr->l);
        for (size_t i = 0; one && i < n; i++) {
            double fr = tfm[i], D = (double)fts_index_row_len(ix, pos[i]), score = 0.0;
            score += fc->idf[0] * ((fr * (k1 + 1.0)) / (fr + k1 * (1 - b + b * D / fc->avgdl)));
            double sc = -1.0 * score;
            topk_add(&tk, desc ? -sc : sc, pos[i]);
        }
        if (one) n = 0;
        /* only ORs (or only ANDs) over words: every phrase's hits in a
         * matching row are its counts (bag_hits gives the same) */
        bool flat = n && qr->kind != FQ_PHRASE && (flat_tree(qr, FQ_OR) || flat_tree(qr, FQ_AND));
        for (size_t i = 0; flat && i < n; i++) {
            double D = (double)fts_index_row_len(ix, pos[i]), score = 0.0;
            for (int j = 0; j < fc->nphr; j++) {
                double fr = tfm[(size_t)j * n + i];
                score += fc->idf[j] * ((fr * (k1 + 1.0)) / (fr + k1 * (1 - b + b * D / fc->avgdl)));
            }
            double sc = -1.0 * score;
            topk_add(&tk, desc ? -sc : sc, pos[i]);
        }
        if (flat) n = 0;
        for (size_t i = 0; i < n; i++) {
            for (int j = 0; j < fc->nphr; j++) {
                tf[j] = tfm[(size_t)j * n + i];
                fc->freq[j] = 0.0;
            }
            int next = 0;
            bag_hits(fc->q, true, tf, fc->freq, &next);
            double D = (double)fts_index_row_len(ix, pos[i]), score = 0.0;
            for (int j = 0; j < fc->nphr; j++) {
                double fr = fc->freq[j];
                score += fc->idf[j] * ((fr * (k1 + 1.0)) / (fr + k1 * (1 - b + b * D / fc->avgdl)));
            }
            double sc = -1.0 * score;
            topk_add(&tk, desc ? -sc : sc, pos[i]);
        }
        n = 0; /* (scored: skip the row loop) */
    }
    if (!exact && fc->hit_q == fc->q) {
        /* one phrase: the rows that hold it (bm25_stats found them) among
         * the candidates are the matches; the others need no test */
        bool sorted = true;
        for (size_t i = 1; i < n && sorted; i++) sorted = pos[i - 1] < pos[i];
        if (sorted) {
            for (size_t i = 0, h = 0; i < n && h < fc->nhit_rows; i++) {
                while (h < fc->nhit_rows && fc->hit_rows[h] < pos[i]) h++;
                if (h == fc->nhit_rows || fc->hit_rows[h] != pos[i]) continue;
                double sc;
                if (fc->hit_tf) { /* bm25_row's arithmetic with the pair's count */
                    const double k1 = 1.2, b = 0.75;
                    double fr = fc->hit_tf[h], D = (double)fts_index_row_len(ix, pos[i]), score = 0.0;
                    score += fc->idf[0] * ((fr * (k1 + 1.0)) / (fr + k1 * (1 - b + b * D / fc->avgdl)));
                    sc = -1.0 * score;
                } else {
                    sc = bm25_row(fc, forward_row(ctx, fc, ix, pos[i]), w, true);
                }
                topk_add(&tk, desc ? -sc : sc, pos[i]);
            }
            n = 0; /* (scored: skip the row loop) */
        }
    }
    for (size_t i = 0; i < n; i++) {
        ColToks *cols = forward_row(ctx, fc, ix, pos[i]);
        if (exact) {
            double sc = bm25_bag(fc, cols, terms, tf);
            topk_add(&tk, desc ? -sc : sc, pos[i]);
            continue;
        }
        if (!node_match(fc->q, cols, f, fc->only_col)) continue;
        double sc = bm25_row(fc, cols, w, true);
        topk_add(&tk, desc ? -sc : sc, pos[i]);
    }
    uint32_t *o = arena_alloc_raw(ctx->arena, sizeof *o * (tk.m + 1));
    size_t no = 0;
    /* ties with the k-th stay: later ORDER BY terms decide them */
    for (size_t i = 0; i < tk.m; i++) {
        if (tk.nh < tk.k || tk.all[i].s <= tk.h[0]) o[no++] = tk.all[i].r;
    }
    fts_index_positions(ix, o, no);
    *out = o;
    *nout = no;
    return true;
}
