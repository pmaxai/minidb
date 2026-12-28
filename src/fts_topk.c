/* `… WHERE t MATCH q ORDER BY rank LIMIT k`: the rows that can be among
 * the first k, from the postings (fts_match.h). */
#include "fts_match_int.h"

#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "fts_index_int.h"
#include "neon.h"
#include "util.h"

#if defined(__x86_64__)
#include <immintrin.h>
#endif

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

enum { ALL = -1 }; /* TopK.k: every row is wanted */

static inline void topk_add(TopK *t, double s, uint32_t r) {
    if (t->k == 0) return;
    if (t->k == (size_t)ALL) {
        t->all[t->m++] = (Scored){s, r};
        return;
    }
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

/* ---- weights ----
 * bm25(t, 10.0, 1.0): a hit counts as much as its column weighs. The
 * postings say how often a word is in a row, not where: that is counted in
 * all columns but the longest, which has the rest. Rows whose rank would not
 * do if all hits had the largest weight are not looked at. */

/* The column with most of the tokens, by some of the rows. */
static int longest_column(const FtsIndex *ix, const FtsTable *f, const uint32_t *pos, size_t n) {
    size_t *sum = xcalloc((size_t)f->ncols + 1, sizeof *sum);
    int best = 0;
    for (size_t i = 0; i < n; i += n / 32 + 1) {
        for (int c = 0; c < f->ncols; c++) {
            size_t m;
            fts_index_row_col(ix, pos[i], c, &m);
            if (!f->unindexed[c]) sum[c] += m;
        }
    }
    for (int c = 1; c < f->ncols; c++) {
        if (sum[c] > sum[best]) best = c;
    }
    free(sum);
    return best;
}

/* n hits of weight w more, as if each were added (fts_bm25_row). */
static double add_hits(double sum, double w, double n, bool whole) {
    if (whole) return sum + w * n;
    for (; n > 0; n--) sum += w;
    return sum;
}

typedef struct Weighted {
    FtsMatchCache *fc;
    const FtsIndex *ix;
    const FqTerm *const *terms;
    const double *w;
    int rest;            /* the longest column */
    bool flat, whole;    /* every word there counts; sums of the weights are exact in any order */
    double *count, *tf;  /* per word and column; per word */
} Weighted;

/* fts_bm25_row of slot r, where word j is x->tf[j] times. */
static double weighted_rank(Weighted *x, uint32_t r) {
    FtsMatchCache *fc = x->fc;
    const FtsTable *f = fts_match_table(fc)->fts;
    const int np = fc->nphr, nc = f->ncols;
    memset(x->count, 0, sizeof *x->count * (size_t)np * (size_t)nc);
    for (int j = 0; j < np; j++) x->count[j * nc + x->rest] = x->tf[j];
    for (int c = 0; c < nc; c++) {
        size_t m;
        if (c == x->rest || f->unindexed[c]) continue;
        const uint32_t *id = fts_index_row_col(x->ix, r, c, &m);
        for (size_t s = 0; s < m; s++) {
            for (int j = 0; j < np; j++) {
                const double hit = fq_term_has(x->terms[j], id[s]);
                x->count[j * nc + c] += hit;
                x->count[j * nc + x->rest] -= hit;
            }
        }
    }
    if (!x->flat) {
        int next = 0;
        for (int j = 0; j < np; j++) fc->freq[j] = 0.0;
        bag_hits(fc->q, true, x->tf, fc->freq, &next); /* (which words count) */
    }
    const double k1 = 1.2, b = 0.75, D = (double)fts_index_row_len(x->ix, r);
    double score = 0.0;
    for (int j = 0; j < np; j++) {
        double fr = 0.0;
        for (int c = 0; c < nc && (x->flat || fc->freq[j] != 0); c++) fr = add_hits(fr, x->w[c], x->count[j * nc + c], x->whole);
        score += fc->idf[j] * ((fr * (k1 + 1.0)) / (fr + k1 * (1 - b + b * D / fc->avgdl)));
    }
    return -1.0 * score;
}

static void weighted_topk(EvalCtx *ctx, FtsMatchCache *fc, const FtsIndex *ix, const FqTerm *const *terms, const uint32_t *pos, size_t n,
                          const double *tfm, const double *w, bool desc, TopK *tk) {
    enum { BLOCK = 128 };
    if (!tk->k) return;
    const FtsTable *f = fts_match_table(fc)->fts;
    Arena *a = ctx->arena;
    const int np = fc->nphr, nc = f->ncols;
    Weighted x = {fc, ix, terms, w, longest_column(ix, f, pos, n), flat_tree(fc->q, FQ_OR) || flat_tree(fc->q, FQ_AND), true,
                  arena_alloc(a, sizeof(double) * ((size_t)np * (size_t)nc + 1)), arena_alloc(a, sizeof(double) * ((size_t)np + 1))};
    bool bounded = !desc;
    double most = 0;
    for (int c = 0; c < nc; c++) {
        const double k = w[c] * 1024;
        x.whole &= k >= -1e9 && k <= 1e9 && k == (double)(int64_t)k;
        bounded &= w[c] >= 0;
        most = w[c] > most && !f->unindexed[c] ? w[c] : most;
    }
    const double k1 = 1.2, b = 0.75;
    for (size_t from = 0; from < n; from += BLOCK) {
        const size_t to = from + BLOCK < n ? from + BLOCK : n;
        uint32_t left[BLOCK];
        double best[BLOCK]; /* no rank is better */
        size_t m = 0;
        for (size_t i = from; i < to; i++) {
            double top = HUGE_VAL;
            if (bounded) {
                const double K = k1 * (1 - b + b * (double)fts_index_row_len(ix, pos[i]) / fc->avgdl);
                top = 0;
                for (int j = 0; j < np; j++) {
                    const double fr = tfm[(size_t)j * n + i] * most;
                    if (fr > 0) top += fc->idf[j] * (fr * (k1 + 1.0) / (fr + K));
                }
                top *= 1 + 1e-9; /* (rounded otherwise) */
            }
            best[m] = -top;
            if (tk->nh < tk->k || -top <= tk->h[0]) left[m++] = (uint32_t)i;
        }
        for (size_t s = 0; s < m; s++) fts_index_prefetch(ix, pos[left[s]], false);
        for (size_t s = 0; s < m; s++) {
            if (s + 4 < m) fts_index_prefetch(ix, pos[left[s + 4]], true);
            if (tk->nh == tk->k && best[s] > tk->h[0]) continue;
            for (int j = 0; j < np; j++) x.tf[j] = tfm[(size_t)j * n + left[s]];
            const double sc = weighted_rank(&x, pos[left[s]]);
            topk_add(tk, desc ? -sc : sc, pos[left[s]]);
        }
    }
}

/* Of the candidates pos, those that match and may be among the k best, scored
 * (to->all: slots of the index). */
static bool score_all(EvalCtx *ctx, FtsMatchCache *fc, Value q, const uint32_t *pos, size_t n, size_t k, bool desc, bool cands_exact, const double *weights,
                      TopK *to, const FtsIndex **index) {
    if (!fts_ensure_query(ctx, fc, q)) return false;
    const FtsIndex *ix = fts_index_get(fts_match_table(fc), ctx->arena);
    if (!ix || !fts_bm25_stats(ctx, fc)) return false;
    fts_resolve_tree(fc->q, ix, ctx->arena);
    pos = fts_index_slots(ix, pos, n, ctx->arena);
    const FtsTable *f = fts_match_table(fc)->fts;
    double *w = arena_alloc(ctx->arena, sizeof(double) * ((size_t)f->ncols + 1));
    for (int c = 0; c < f->ncols; c++) w[c] = weights ? weights[c] : 1.0;
    size_t kk = k == (size_t)ALL ? 0 : k < n ? k : n; /* (LIMIT may be near INT64_MAX: at most n rows anyway) */
    TopK tk = {arena_alloc_raw(ctx->arena, sizeof(double) * (kk + 1)), k == (size_t)ALL ? k : kk, 0,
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
    const bool counted = exact && bag_counts(ix, terms, fc->nphr, pos, n, tfm, ctx->arena);
    if (counted && weights) {
        weighted_topk(ctx, fc, ix, terms, pos, n, tfm, w, desc, &tk);
        n = 0;
    } else if (counted) {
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
                if (fc->hit_tf && !weights) { /* bm25_row's arithmetic with the pair's count */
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
        if (exact && !weights) {
            double sc = bm25_bag(fc, cols, terms, tf);
            topk_add(&tk, desc ? -sc : sc, pos[i]);
            continue;
        }
        if (!fts_node_match(fc->q, cols, f, fc->only_col)) continue;
        double sc = fts_bm25_row(fc, cols, w, true);
        topk_add(&tk, desc ? -sc : sc, pos[i]);
    }
    *to = tk;
    *index = ix;
    return true;
}

bool fts_match_topk(EvalCtx *ctx, FtsMatchCache *fc, Value q, const uint32_t *pos, size_t n, size_t k, bool desc,
                    bool cands_exact, const double *weights, const uint32_t **out, size_t *nout) {
    TopK tk = {0};
    const FtsIndex *ix;
    if (!score_all(ctx, fc, q, pos, n, k < n ? k : n, desc, cands_exact, weights, &tk, &ix)) return false;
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

bool fts_match_scores(EvalCtx *ctx, FtsMatchCache *fc, Value q, const uint32_t *pos, size_t n, const double *weights, const uint32_t **out, const double **score,
                      size_t *nout) {
    TopK tk = {0};
    const FtsIndex *ix;
    if (!score_all(ctx, fc, q, pos, n, (size_t)ALL, false, true, weights, &tk, &ix)) return false;
    uint32_t *o = arena_alloc_raw(ctx->arena, sizeof *o * (tk.m + 1));
    double *s = arena_alloc_raw(ctx->arena, sizeof *s * (tk.m + 1));
    for (size_t i = 0; i < tk.m; i++) o[i] = tk.all[i].r, s[i] = tk.all[i].s;
    fts_index_positions(ix, o, tk.m);
    *out = o;
    *score = s;
    *nout = tk.m;
    return true;
}

/* ---- one word, all rows at once ----
 *
 * When only one word (or prefix) counts for the score, `word` or `word NOT
 * anything`, a row's rank depends on two small numbers: how often the word
 * occurs in it, and how many words it has. The first is added up in a byte
 * per row, the second lies in the index (FtsIndex.len), and the k-th best
 * rank so far is, for each count, a largest length: 32 rows are compared
 * at once, and only those that pass are scored. */

enum { COUNTS = 64, STEP = 2048, DENSE_MIN = 1500, DENSE_K = 1000 };

typedef struct Dense {
    const FtsMatchCache *fc;
    const uint8_t *count;
    const uint16_t *len;
    uint16_t most[COUNTS]; /* per count: rows with at most so many words can be among the first k (0: none);
                              the last one: for all larger counts */
    double limit;          /* the rank these are for */
    uint8_t top;           /* the largest count there is (at most COUNTS − 1) */
} Dense;

/* fts_bm25_row's arithmetic; the other phrases have no hits: they add 0. */
static double rank_of(const FtsMatchCache *fc, double fr, double D) {
    const double k1 = 1.2, b = 0.75;
    double score = 0.0;
    score += fc->idf[0] * ((fr * (k1 + 1.0)) / (fr + k1 * (1 - b + b * D / fc->avgdl)));
    return -1.0 * score;
}

/* The k-th best rank is `limit` now: a longer row has no better rank than a
 * shorter one with the same count (each step of rank_of keeps the order,
 * rounded, too), so the length up to which rows pass only shrinks. */
static void set_limit(Dense *d, double limit) {
    d->limit = limit;
    for (int c = 1; c <= d->top && c < COUNTS - 1; c++) {
        uint32_t lo = 0, hi = d->most[c]; /* lo passes (or is 0); above hi none does */
        while (lo < hi) {
            const uint32_t mid = (lo + hi + 1) / 2;
            if (rank_of(d->fc, c, mid) <= limit) lo = mid;
            else hi = mid - 1;
        }
        d->most[c] = (uint16_t)lo;
    }
}

/* The rows of from … to − 1 that pass, as a bit each in out[0 … ). */
static void pass_plain(const Dense *d, size_t from, size_t to, uint32_t *out) {
    memset(out, 0, sizeof *out * ((to - from + 31) / 32));
    for (size_t i = from; i < to; i++) {
        const uint8_t c = d->count[i];
        if (c && d->len[i] <= d->most[c < COUNTS ? c : COUNTS - 1]) out[(i - from) / 32] |= 1u << ((i - from) % 32);
    }
}

#if defined(__x86_64__)
__attribute__((target("avx512f,avx512bw,avx512vl"))) static void pass_avx512(const Dense *d, size_t from, size_t to, uint32_t *out) {
    const __m512i a = _mm512_loadu_si512(d->most), b = _mm512_loadu_si512(d->most + 32), last = _mm512_set1_epi16(COUNTS - 1);
    for (size_t i = from; i < to; i += 32) {
        const size_t n = to - i;
        const __mmask32 there = n >= 32 ? 0xffffffffu : (1u << n) - 1u;
        const __m256i c8 = _mm256_maskz_loadu_epi8(there, d->count + i);
        const __mmask32 some = _mm256_test_epi8_mask(c8, c8);
        const __m512i c = _mm512_min_epu16(_mm512_cvtepu8_epi16(c8), last);
        const __m512i most = _mm512_permutex2var_epi16(a, c, b);
        out[(i - from) / 32] = _mm512_mask_cmple_epu16_mask(some, _mm512_maskz_loadu_epi16(there, d->len + i), most);
    }
}
#endif

#if defined(__x86_64__) || defined(HAVE_NEON)
/* d->most for the counts 0 … 14 and, as 15, all others, its low and high
 * bytes apart: a table of 16 bytes can be read for 16 rows at once. */
static void split_table(const Dense *d, uint8_t lo[16], uint8_t hi[16]) {
    for (int c = 0; c < 16; c++) {
        const uint16_t m = c < 15 ? d->most[c] : UINT16_MAX;
        lo[c] = (uint8_t)m, hi[c] = (uint8_t)(m >> 8);
    }
}
#endif

#if defined(__x86_64__)
__attribute__((target("avx2"))) static void pass_avx2(const Dense *d, size_t from, size_t to, uint32_t *out) {
    _Alignas(16) uint8_t lo[16], hi[16];
    split_table(d, lo, hi);
    const __m128i tl = _mm_load_si128((const void *)lo), th = _mm_load_si128((const void *)hi), last = _mm_set1_epi8(15);
    const size_t whole = from + (to - from) / 32 * 32;
    for (size_t i = from; i < whole; i += 32) {
        uint32_t bits = 0;
        for (int k = 0; k < 2; k++) {
            const __m128i c = _mm_loadu_si128((const void *)(d->count + i + 16 * k)), at = _mm_min_epu8(c, last);
            const __m128i l = _mm_shuffle_epi8(tl, at), h = _mm_shuffle_epi8(th, at);
            const __m256i most = _mm256_set_m128i(_mm_unpackhi_epi8(l, h), _mm_unpacklo_epi8(l, h));
            const __m256i len = _mm256_loadu_si256((const void *)(d->len + i + 16 * k));
            const __m256i ok = _mm256_cmpeq_epi16(_mm256_max_epu16(len, most), most);
            const __m128i m = _mm_packs_epi16(_mm256_castsi256_si128(ok), _mm256_extracti128_si256(ok, 1));
            bits |= (uint32_t)_mm_movemask_epi8(_mm_andnot_si128(_mm_cmpeq_epi8(c, _mm_setzero_si128()), m)) << 16 * k;
        }
        out[(i - from) / 32] = bits;
    }
    if (whole < to) pass_plain(d, whole, to, out + (whole - from) / 32);
}
#elif defined(HAVE_NEON)
static void pass_neon(const Dense *d, size_t from, size_t to, uint32_t *out) {
    uint8_t lo[16], hi[16];
    split_table(d, lo, hi);
    const size_t whole = from + (to - from) / 32 * 32;
    for (size_t i = from; i < whole; i += 32) {
        out[(i - from) / 32] = neon_short_rows(d->count + i, d->len + i, lo, hi) |
                               neon_short_rows(d->count + i + 16, d->len + i + 16, lo, hi) << 16;
    }
    if (whole < to) pass_plain(d, whole, to, out + (whole - from) / 32);
}
#endif

typedef void (*PassFn)(const Dense *, size_t, size_t, uint32_t *);

static PassFn pass_fn(void) {
#if defined(__x86_64__)
    if (__builtin_cpu_supports("avx512bw") && __builtin_cpu_supports("avx512vl")) return pass_avx512;
    if (__builtin_cpu_supports("avx2")) return pass_avx2;
    return pass_plain;
#elif defined(HAVE_NEON)
    return pass_neon;
#else
    return pass_plain;
#endif
}

bool fts_rank_one_word(EvalCtx *ctx, FtsMatchCache *fc, Value q, size_t k, const uint32_t **pos, size_t *n) {
    if (!fts_ensure_query(ctx, fc, q) || fc->only_col >= 0 || fc->and_prev || !k || k > DENSE_K) return false;
    const FqNode *word = fc->q->kind == FQ_NOT ? fc->q->l : fc->q;
    if (word->kind != FQ_PHRASE || !fts_cands_exact(fc->q)) return false;
    const FqTerm *t = &word->phrases[0].terms[0];
    FtsIndex *ix = t->len ? fts_index_get(fts_match_table(fc), ctx->arena) : NULL;
    if (!ix || ix->cold || ix->tf_full) return false;
    Arena *a = ctx->arena;
    size_t np, total = 0;
    Posting *const *p = fts_term_postings(ix, t, &np, a);
    for (size_t i = 0; i < np; i++) total += p[i]->n;
    if (total < DENSE_MIN) return false;
    const size_t slots = ix->slots.n;
    uint8_t *count = arena_alloc(a, slots + 64);
    int64_t rows = 0;
    uint32_t top = 0;
    for (size_t i = 0; i < np; i++) {
        const Posting *x = p[i];
        for (uint32_t e = 0; e < x->n; e++) {
            const uint32_t c = count[x->pos[e]], sum = c + x->tf[e];
            rows += !c;
            top = sum > top ? sum : top;
            count[x->pos[e]] = sum < 255 ? (uint8_t)sum : 255;
        }
    }
    if (top >= 255) return false; /* (counts that a byte does not hold) */
    if (fc->q->kind == FQ_NOT) {
        const FtsCand r = fts_index_candidates(ix, fc->q->r, a);
        if (r.all) return false;
        for (size_t i = 0; i < r.n; i++) count[r.pos[i]] = 0;
    }
    fts_first_stats(ctx, fc, ix, rows);
    Dense d = {.fc = fc, .count = count, .len = ix->len.items, .top = (uint8_t)(top < COUNTS - 1 ? top : COUNTS - 1)};
    for (int c = 0; c < COUNTS; c++) d.most[c] = UINT16_MAX;
    for (int c = 1; c < COUNTS - 1; c++) d.most[c] = ix->longest;
    TopK tk = {arena_alloc_raw(a, sizeof(double) * (k + 1)), k, 0, NULL, 0};
    VEC(Scored) all = {0};
    const PassFn pass = pass_fn();
    uint32_t bits[STEP / 32];
    for (size_t from = 0; from < slots; from += STEP) {
        const size_t to = from + STEP < slots ? from + STEP : slots;
        if (tk.nh == k && tk.h[0] != d.limit) set_limit(&d, tk.h[0]);
        pass(&d, from, to, bits);
        for (size_t w = 0; w < (to - from + 31) / 32; w++) {
            for (uint32_t b = bits[w]; b; b &= b - 1) {
                const size_t s = from + w * 32 + (size_t)__builtin_ctz(b);
                const double sc = rank_of(fc, count[s], (double)fts_index_row_len(ix, s));
                if (tk.nh == k && sc > tk.h[0]) continue;
                vec_reserve(&all, all.len + 1);
                tk.all = all.items;
                tk.m = all.len;
                topk_add(&tk, sc, (uint32_t)s);
                all.len = tk.m;
            }
        }
    }
    uint32_t *o = arena_alloc_raw(a, sizeof *o * (all.len + 1));
    size_t no = 0;
    for (size_t i = 0; i < all.len; i++) { /* (ties with the k-th stay) */
        if (tk.nh < k || all.items[i].s <= tk.h[0]) o[no++] = all.items[i].r;
    }
    vec_free(&all);
    fts_index_positions(ix, o, no);
    *pos = o;
    *n = no;
    return true;
}
