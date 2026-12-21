/* `… WHERE t MATCH q ORDER BY rank LIMIT k`: the rows that can be among
 * the first k, from the postings (fts_match.h). */
#include "fts_match_int.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "util.h"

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
    if (!fts_ensure_query(ctx, fc, q)) return false;
    const FtsIndex *ix = fts_index_get(fts_match_table(fc), ctx->arena);
    if (!ix || !fts_bm25_stats(ctx, fc)) return false;
    fts_resolve_tree(fc->q, ix, ctx->arena);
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
                    sc = fts_bm25_row(fc, fts_forward_row(ctx, fc, ix, pos[i]), w, true);
                }
                topk_add(&tk, desc ? -sc : sc, pos[i]);
            }
            n = 0; /* (scored: skip the row loop) */
        }
    }
    for (size_t i = 0; i < n; i++) {
        ColToks *cols = fts_forward_row(ctx, fc, ix, pos[i]);
        if (exact) {
            double sc = bm25_bag(fc, cols, terms, tf);
            topk_add(&tk, desc ? -sc : sc, pos[i]);
            continue;
        }
        if (!fts_node_match(fc->q, cols, f, fc->only_col)) continue;
        double sc = fts_bm25_row(fc, cols, w, true);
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
