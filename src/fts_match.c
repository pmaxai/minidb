/* `name MATCH 'query'` for one row: the row's indexed columns are
 * tokenized and the query tree (fts_query.c) is tested against them.
 * A first, index-free method; the posting-list index comes next
 * (docs/FTS.md step c/f). */
#include "fts_match.h"

#include <string.h>

#include "fts_query.h"
#include "util.h"

typedef struct ColToks {
    const char **tok;
    size_t *len;
    size_t n;
} ColToks;

typedef struct TokCollect {
    VEC(const char *) t;
    VEC(size_t) l;
    Arena *a;
} TokCollect;

static int collect(void *ctx, const char *tok, size_t len, size_t start, size_t end) {
    (void)start;
    (void)end;
    TokCollect *c = ctx;
    vec_push(&c->t, arena_strndup(c->a, tok, len));
    vec_push(&c->l, len);
    return 0;
}

static bool term_at(const FqTerm *t, const ColToks *ct, size_t i) {
    if (t->prefix) return ct->len[i] >= t->len && memcmp(ct->tok[i], t->text, t->len) == 0;
    return ct->len[i] == t->len && memcmp(ct->tok[i], t->text, t->len) == 0;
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

static bool node_match(const FqNode *n, const ColToks *cols, const FtsTable *f) {
    switch (n->kind) {
    case FQ_AND: return node_match(n->l, cols, f) && node_match(n->r, cols, f);
    case FQ_OR: return node_match(n->l, cols, f) || node_match(n->r, cols, f);
    case FQ_NOT: return node_match(n->l, cols, f) && !node_match(n->r, cols, f);
    case FQ_PHRASE: break;
    }
    for (int c = 0; c < f->ncols; c++) {
        if (f->unindexed[c] || (n->cols && !n->cols[c])) continue;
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
    if (q.type == VT_NULL) {
        *out = v_int(0);
        return true;
    }
    if (q.type != VT_TEXT) q = value_to_text(ctx->arena, q);
    if (!fc->q || fc->qlen != q.n || memcmp(fc->qtext, q.u.s, q.n) != 0) {
        fc->q = fts_query_parse(ctx->arena, q.u.s, q.n, t, fc->off, ctx->err);
        if (!fc->q) return false;
        fc->qtext = arena_strndup(ctx->arena, q.u.s, q.n);
        fc->qlen = q.n;
    }
    ColToks *cols = arena_alloc(ctx->arena, sizeof(ColToks) * ((size_t)f->ncols + 1));
    for (int c = 0; c < f->ncols; c++) {
        if (f->unindexed[c] || row[c].type == VT_NULL) continue;
        Value v = row[c];
        if (v.type != VT_TEXT && v.type != VT_BLOB) v = value_to_text(ctx->arena, v);
        TokCollect tc = {.a = ctx->arena};
        fts_tokenize(f->tok, v.u.s, v.n, &tc, collect);
        cols[c].n = tc.t.len;
        cols[c].tok = arena_alloc(ctx->arena, sizeof(char *) * (tc.t.len + 1));
        cols[c].len = arena_alloc(ctx->arena, sizeof(size_t) * (tc.t.len + 1));
        if (tc.t.len) {
            memcpy(cols[c].tok, tc.t.items, sizeof(char *) * tc.t.len);
            memcpy(cols[c].len, tc.l.items, sizeof(size_t) * tc.t.len);
        }
        vec_free(&tc.t);
        vec_free(&tc.l);
    }
    *out = v_int(node_match(fc->q, cols, f));
    return true;
}
