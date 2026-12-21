/* The search of method ivf_est below recall 1: lists in the order of what
 * may be in them, until few of the nearest rows can be missing
 * (ivf_est.c); in each, the rows whose short codes (ivf_bits.h) do not say
 * they are farther than the k-th so far get their exact distance. */
#include "ivf_int.h"

#include <math.h>

enum { BATCH = 4 }; /* rows read together: their misses overlap */

typedef struct Walk {
    const Ivf *ix;
    int col;
    const float *q;
    IvfKeep keep;
    void *ud;
    IvfTop *top;
    const IvfEntry *wait[BATCH]; /* rows whose exact distance is wanted */
    int nwait;
} Walk;

static bool flush(Walk *w) {
    int n = w->nwait, m = 0;
    w->nwait = 0;
    for (int i = 0; i < n; i++) __builtin_prefetch(w->wait[i]->row);
    if (w->keep) {
        for (int i = 0; i < n; i++) {
            bool err = false;
            if (w->keep(w->ud, w->wait[i]->pos, &err)) w->wait[m++] = w->wait[i];
            else if (err) return false;
        }
        n = m;
    }
    if (n > 1) {
        for (int i = 0; i < n; i++) {
            const char *v = (const char *)w->wait[i]->row->vals[w->col].u.v;
            for (uint32_t o = 0; o < w->ix->dims * 4; o += 64) __builtin_prefetch(v + o);
        }
    }
    for (int i = 0; i < n; i++) {
        double d;
        if (!ivf_exact(w->ix, w->wait[i], w->col, w->q, &d)) return false;
        ivf_top_add(w->top, d, w->wait[i]->pos);
    }
    return true;
}

static bool want(Walk *w, uint32_t entry) {
    const IvfEntry *e = &w->ix->ent[entry];
    __builtin_prefetch(e);
    w->wait[w->nwait++] = e;
    return w->nwait < BATCH || flush(w);
}

/* Half the squared distance of the k-th row so far. */
static float limit(const Walk *w) {
    const IvfTop *t = w->top;
    if (t->hn < t->k) return INFINITY;
    return (float)(w->ix->l2 ? t->h[0] * t->h[0] / 2 : t->h[0]);
}

bool ivf_est_walk(const Ivf *ix, int col, const float *q, const float *qn, const uint16_t *qb, double qq, const float *qc,
                  IvfKeep keep, void *ud, const IvfMode *mode, IvfTop *top, IvfStats *st) {
    enum { PART = 2048, AHEAD = 8 };
    Arena *a = top->a;
    IvfEstQuery e;
    ivf_est_begin(&e, ix, qn, qb, qq, qc, top->k, mode, a);
    BitQuery bq;
    if (ix->stride) bits_query(&bq, qn, ix->dims, a);
    double errs2;
    const double errs = ivf_est_errors(&e, &errs2);
    uint32_t *pick = arena_alloc_raw(a, sizeof(uint32_t) * PART);
    float *est = arena_alloc_raw(a, sizeof(float) * PART), *low = arena_alloc_raw(a, sizeof(float) * PART);
    Walk w = {ix, col, q, keep, ud, top, {0}, 0};
    bool asked = false;
    size_t look = 1; /* lists to read before the next look at whether that is enough */
    for (;;) {
        if (top->hn == top->k && st->lists_scanned >= look) {
            double D = ix->l2 ? top->h[0] * top->h[0] : 2 * top->h[0];
            if (ivf_est_enough(&e, D)) return true;
            if (!asked && st->lists_scanned >= 8) {
                asked = true;
                if (ivf_est_rows(&e, D) > ix->nent / 4) return false;
            }
            look = st->lists_scanned + 1 + st->lists_scanned / 8;
        }
        int c = ivf_est_next(&e);
        if (c < 0) return true;
        const IvfList *L = &ix->lists[c];
        st->lists_scanned++;
        st->rows_tested += L->n;
        if (!ix->stride) {
            for (uint32_t m = 0; m < L->n; m++) {
                if (!want(&w, L->ent[m])) return false;
            }
            if (!flush(&w)) return false;
            continue;
        }
        /* (qc may be from rounded centroids: good enough to order lists, not
         * for rows closer together than that) */
        const double p = ivf_dotf(qn, ix->cent + (size_t)c * ix->dims, ix->dims), cc = ix->cnorm[c];
        const double d2 = qq + cc - 2 * p > 0 ? qq + cc - 2 * p : 0;
        const float more = (float)ivf_d2_error(qq, cc); /* the rounding of the estimates themselves */
        const float base = (float)(qq / 2 - p), slack = (float)(errs * sqrt(d2 + bq.round)),
                    slack2 = (float)(errs2 * sqrt(d2 + bq.round2));
        for (uint32_t from = 0; from < L->n; from += PART) {
            uint32_t n = L->n - from < PART ? L->n - from : PART;
            const uint8_t *codes = L->bits + (size_t)from * ix->stride, *codes2 = L->bits2 + (size_t)from * ix->stride2;
            const uint32_t *ent = L->ent + from;
            float lim = limit(&w) + more;
            n = bits_scan(&bq, codes, n, base, slack, lim, pick, est, low);
            /* until there are k rows: the ones that look nearest, so that
             * the limit is tight for all others */
            for (uint32_t tried = 0; top->hn < top->k && tried < n; tried++) {
                int i = ivf_argmin(est, (int)n);
                est[i] = low[i] = INFINITY;
                if (!want(&w, ent[pick[i]])) return false;
                if (top->hn + (size_t)w.nwait >= top->k && !flush(&w)) return false;
            }
            if (top->hn < top->k) continue; /* (that was all of them) */
            lim = limit(&w) + more;
            for (uint32_t i = 0; i < n; i++) {
                if (low[i] > lim) continue;
                if (i + AHEAD < n) {
                    const uint8_t *next = codes2 + (size_t)pick[i + AHEAD] * ix->stride2;
                    __builtin_prefetch(next);
                    __builtin_prefetch(next + 64);
                }
                float err, d = bits_refine(&bq, codes + (size_t)pick[i] * ix->stride, codes2 + (size_t)pick[i] * ix->stride2,
                                           base, &err);
                if (d - slack2 * err > lim) continue;
                if (!want(&w, ent[pick[i]])) return false;
                lim = limit(&w) + more;
            }
            if (!flush(&w)) return false;
        }
    }
}
