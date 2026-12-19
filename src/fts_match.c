/* `name MATCH 'query'` for one row: the row's indexed columns are
 * tokenized and the query tree (fts_query.c) is tested against them.
 * A first, index-free method; the posting-list index comes next
 * (docs/FTS.md step c/f). */
#include "fts_match.h"

#include <string.h>

#include "fts_query.h"
#include "util.h"

/* One column's tokens: token i is buf + off[i], len[i] bytes. */
typedef struct ColToks {
    const char *buf;
    const size_t *off, *len;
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
        size_t last = n->caret ? 1 : ct->n;
        for (size_t s = 0; s < last; s++) {
            if (phrase_at(&n->phrases[0], ct, s)) return true;
        }
    }
    return false;
}

bool fts_match_row(EvalCtx *ctx, FtsMatchCache *fc, const Value *row, Value q, Value *out) {
    const Table *t = fc->t;
    const FtsTable *f = t->fts;
    if (q.type == VT_NULL) q = v_text("", 0); /* SQLite: a syntax error */
    if (q.type != VT_TEXT) q = value_to_text(ctx->arena, q);
    if (!fc->q || fc->qlen != q.n || memcmp(fc->qtext, q.u.s, q.n) != 0) {
        fc->q = fts_query_parse(ctx->arena, q.u.s, q.n, t, fc->off, ctx->err);
        if (!fc->q) return false;
        fc->qtext = arena_strndup(ctx->arena, q.u.s, q.n);
        fc->qlen = q.n;
    }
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
        cols[c].n = hi - lo;
    }
    *out = v_int(node_match(fc->q, cols, f, fc->only_col));
    return true;
}
