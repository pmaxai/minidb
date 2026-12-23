/* Method ivf_probe: the recall curve measured at build (see ivf.h
 * ivf_calibrate) and the number of lists a target needs. */
#include "ivf_int.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "distance.h"
#include "util.h"

const size_t ivf_depths[IVF_DEPTHS] = {10, 100, 1000};

enum {
    CAL_SAMPLES = 128, /* rows used as queries */
    CAL_MAX = 1024     /* probes measured at most */
};

/* Recall margin over the target: the curve is a sample mean (128 queries
 * x 10+ neighbours; its standard error is ~0.005 at 0.95), and queries
 * that are not table rows sit a little farther from the lists. */
static const double MARGIN = 0.015;

typedef struct Nb {
    double d;
    uint32_t pos;
} Nb;

static int by_d(const void *a, const void *b) {
    double x = ((const Nb *)a)->d, y = ((const Nb *)b)->d;
    return (x > y) - (x < y);
}

static int by_key(const void *a, const void *b, void *ctx) {
    const double *d2 = ctx;
    double x = d2[*(const int *)a], y = d2[*(const int *)b];
    return (x > y) - (x < y);
}

void ivf_calibrate(Ivf *ix, const Table *t, int col) {
    free(ix->curve);
    ix->curve = NULL;
    ix->cal_rows = t->rows.len;
    ivf_pack(ix); /* (positions and slots are the same then) */
    size_t n = ivf_some(ix);
    if (ix->nodd || n < 64 || ix->nlist < 2) return;
    int cmax = ix->nlist < CAL_MAX ? ix->nlist : CAL_MAX;
    uint32_t dims = ix->dims;
    double *hits = xcalloc((size_t)IVF_DEPTHS * (size_t)(cmax + 1), sizeof(double));
    size_t used[IVF_DEPTHS] = {0};
    Arena a;
    arena_init(&a, 1 << 20);
    int *rank = xmalloc(sizeof(int) * (size_t)ix->nlist);
    int *order = xmalloc(sizeof(int) * (size_t)ix->nlist);
    double *d2 = xmalloc(sizeof(double) * (size_t)ix->nlist);
    size_t samples = n < CAL_SAMPLES ? n : CAL_SAMPLES;
    for (size_t s = 0; s < samples; s++) {
        arena_reset(&a);
        uint32_t qpos = ivf_some_slot(ix, (s * n + n / 2) / samples); /* spread over the table */
        const IvfEntry *qe = &ix->ent[qpos];
        if (qe->list == UINT32_MAX) continue;
        const float *q = qe->row->vals[col].u.v;
        /* the exact neighbours, deepest depth (the row itself dropped) */
        size_t deep = ivf_depths[IVF_DEPTHS - 1];
        if (deep + 1 > n) deep = n - 1;
        uint32_t *pos;
        size_t np;
        IvfStats st;
        if (!ivf_search(ix, t, col, q, dims, deep + 1, NULL, NULL, &a, &pos, &np, &st, NULL, NULL)) continue;
        Nb *nb = arena_alloc_raw(&a, sizeof(Nb) * (np + 1));
        size_t m = 0;
        for (size_t i = 0; i < np; i++) {
            if (pos[i] == qpos) continue;
            Value v = ix->ent[pos[i]].row->vals[col];
            double d;
            if (ix->l2) d = distance_l2(v.u.v, q, dims);
            else if (!distance_cosine(v.u.v, q, dims, &d)) continue;
            nb[m++] = (Nb){d, pos[i]};
        }
        qsort(nb, m, sizeof *nb, by_d);
        /* the lists in the order a search takes them */
        float *qn = arena_alloc_raw(&a, sizeof(float) * (dims + 1));
        double ss = 0;
        for (uint32_t i = 0; i < dims; i++) ss += (double)q[i] * q[i];
        for (uint32_t i = 0; i < dims; i++) qn[i] = ix->l2 ? q[i] : (float)(q[i] / sqrt(ss));
        int *pl;
        double *pd;
        int npc = ivf_probe_lists(ix, qn, &a, &pl, &pd);
        if (npc >= 0) { /* the search's candidates only; other lists are never probed */
            for (int c = 0; c < ix->nlist; c++) rank[c] = INT32_MAX;
            for (int r = 0; r < npc; r++) rank[pl[r]] = r;
        } else {
            ivf_center_d2(ix, qn, &a, d2);
            for (int c = 0; c < ix->nlist; c++) order[c] = c;
            sort_with(order, (size_t)ix->nlist, sizeof *order, by_key, d2);
            for (int r = 0; r < ix->nlist; r++) rank[order[r]] = r;
        }
        for (int di = 0; di < IVF_DEPTHS; di++) {
            size_t depth = ivf_depths[di];
            if (depth > m) break;
            /* neighbour j is found once its list's rank < p */
            double *h = hits + (size_t)di * (size_t)(cmax + 1);
            for (size_t j = 0; j < depth; j++) {
                int r = rank[ix->ent[nb[j].pos].list];
                if (r < cmax) h[r + 1] += 1.0 / (double)depth;
            }
            used[di]++;
        }
    }
    ix->curve = xmalloc(sizeof(float) * (size_t)IVF_DEPTHS * (size_t)(cmax + 1));
    ix->cmax = cmax;
    for (int di = 0; di < IVF_DEPTHS; di++) {
        float *c = ix->curve + (size_t)di * (size_t)(cmax + 1);
        double *h = hits + (size_t)di * (size_t)(cmax + 1);
        double acc = 0;
        for (int p = 0; p <= cmax; p++) {
            acc += h[p];
            c[p] = used[di] ? (float)(acc / (double)used[di]) : 0.0f; /* (no samples: never reached) */
        }
    }
    free(hits);
    free(rank);
    free(order);
    free(d2);
    arena_free(&a);
}

int ivf_nprobe(Ivf *ix, const Table *t, int col, double target, size_t k, double sel) {
    if (target >= 1.0 || k == 0) return 0;
    if (!ix->cal_rows || t->rows.len > ix->cal_rows + ix->cal_rows / 4 || t->rows.len < ix->cal_rows - ix->cal_rows / 4)
        ivf_calibrate(ix, t, col);
    if (!ix->curve) return 0;
    double want = (double)k / (sel > 1e-6 ? sel : 1e-6); /* the k kept rows are about this deep among all */
    int di = 0;
    while (di < IVF_DEPTHS && (double)ivf_depths[di] < want) di++;
    if (di == IVF_DEPTHS) return 0; /* deeper than measured: exact */
    double goal = target + MARGIN;
    if (goal > 1.0) return 0;
    const float *c = ix->curve + (size_t)di * (size_t)(ix->cmax + 1);
    for (int p = 1; p <= ix->cmax; p++) {
        if (c[p] >= goal) return p;
    }
    return 0;
}
