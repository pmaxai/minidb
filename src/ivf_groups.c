/* A level above the lists of an ivf index (ivf_int.h "Groups"): groups of
 * lists whose centroids lie together, so that a search need not multiply
 * the query with every list's centroid.
 *
 * The exact search's pass over all centroids reads 768 KB at 2000 lists,
 * whatever the query, and is a seventh of such a search; real data comes
 * in clusters that k-means splits into several lists each (the bench's 1M
 * rows: 300 clusters, 2000 lists), whose centroids lie close together.
 * A group has a centre g and a radius R: every row of every list of the
 * group is within R of g (for list c: |g − c| + the list's radius). So
 * |q − g| − R is a lower bound for the whole group, below the bound of
 * each of its lists (triangle inequality), and a walk that takes lists
 * nearest bound first can take groups the same way: a group that comes up
 * is opened (its lists scored and put into the order), and one whose
 * bound is beyond the k-th distance is never opened. The bound only
 * prunes when the k-th distance is known to be small, that is on the way,
 * not before the walk: with the k-th distance's first upper bound nearly
 * every group could matter (measured: proposals/vector_index-tree.md).
 *
 * Made with the centroids, from the coarse groups of the build (a list is
 * only compared with lists of its coarse group): a list joins the nearest
 * leader within tau, else it leads a new group; tau = 1.5 × the median
 * distance to the 4th nearest list. Not in the file: made again when the
 * index is loaded. MINIDB_IVF_GROUPS=0 switches them off. */
#include "ivf_int.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "util.h"

struct IvfGroups {
    int n;
    float *cent, *cnorm;   /* n × dims centres, |g|² */
    IvfBytes *cent8;       /* … in 8 bits (NULL: the floats are multiplied), with */
    float *cerr8, *cnr;    /* each one's rounding error and |g|, rounded up */
    uint32_t *start, *mem; /* group g's lists: mem[start[g] .. start[g + 1]) */
    uint32_t *of;          /* list → group */
    float *off;            /* list → |centroid − its group's centre|, rounded up */
    float *R;              /* group → the largest off + radius of its lists, rounded up */
};

enum { LISTS_LEAST = 256, NEAR = 4 };

void ivf_groups_free(IvfGroups *g) {
    if (!g) return;
    free(g->cent);
    free(g->cnorm);
    ivf_bytes_free(g->cent8);
    free(g->cerr8);
    free(g->cnr);
    free(g->start);
    free(g->mem);
    free(g->of);
    free(g->off);
    free(g->R);
    free(g);
}

static int by_float(const void *a, const void *b) {
    float x = *(const float *)a, y = *(const float *)b;
    return (x > y) - (x < y);
}

static float up(double x) {
    float f = (float)x;
    return (double)f < x ? nextafterf(f, INFINITY) : f;
}

static double dist2(const Ivf *ix, uint32_t a, uint32_t b) {
    const double d2 = (double)ix->cnorm[a] + ix->cnorm[b] -
                      2.0 * ivf_dotf(ix->cent + (size_t)a * ix->dims, ix->cent + (size_t)b * ix->dims, ix->dims);
    return d2 > 0 ? d2 : 0;
}

void ivf_groups_make(Ivf *ix) {
    ivf_groups_free(ix->groups);
    ix->groups = NULL;
    const char *env = getenv("MINIDB_IVF_GROUPS");
    if ((env && *env == '0') || !ix->coarse || ix->nlist < LISTS_LEAST) return;
    const int nl = ix->nlist;
    const uint32_t dims = ix->dims;
    /* tau: from how near each list's 4th nearest list of its coarse group is */
    float *near = xmalloc(sizeof(float) * (size_t)(nl + 1));
    int nnear = 0;
    for (int cg = 0; cg < ix->ncoarse; cg++) {
        const uint32_t a = ix->gstart[cg], b = ix->gstart[cg + 1];
        for (uint32_t i = a; i < b && b - a > NEAR; i++) {
            double best[NEAR];
            for (int k = 0; k < NEAR; k++) best[k] = INFINITY;
            for (uint32_t j = a; j < b; j++) {
                if (j == i) continue;
                double d2 = dist2(ix, ix->gmem[i], ix->gmem[j]);
                for (int k = 0; k < NEAR; k++) {
                    if (d2 < best[k]) {
                        double t = best[k];
                        best[k] = d2, d2 = t;
                    }
                }
            }
            near[nnear++] = (float)sqrt(best[NEAR - 1]);
        }
    }
    if (nnear < LISTS_LEAST / 2) {
        free(near);
        return;
    }
    qsort(near, (size_t)nnear, sizeof *near, by_float);
    const double tau = 1.5 * near[nnear / 2];
    free(near);
    /* leaders */
    IvfGroups *g = xcalloc(1, sizeof *g);
    g->of = xmalloc(sizeof(uint32_t) * (size_t)(nl + 1));
    uint32_t *lead = xmalloc(sizeof(uint32_t) * (size_t)(nl + 1));
    int ng = 0;
    for (int cg = 0; cg < ix->ncoarse; cg++) {
        const int first = ng;
        for (uint32_t i = ix->gstart[cg]; i < ix->gstart[cg + 1]; i++) {
            const uint32_t c = ix->gmem[i];
            int at = -1;
            double least = tau * tau;
            for (int k = first; k < ng; k++) {
                const double d2 = dist2(ix, c, lead[k]);
                if (d2 <= least) least = d2, at = k;
            }
            if (at < 0) at = ng, lead[ng++] = c;
            g->of[c] = (uint32_t)at;
        }
    }
    free(lead);
    if (ng * 2 > nl) { /* (hardly any list has a neighbour: a pass over groups and lists would cost more) */
        ivf_groups_free(g);
        return;
    }
    g->n = ng;
    g->start = xcalloc((size_t)ng + 2, sizeof(uint32_t));
    g->mem = xmalloc(sizeof(uint32_t) * (size_t)(nl + 1));
    for (int c = 0; c < nl; c++) g->start[g->of[c] + 1]++;
    for (int k = 0; k < ng; k++) g->start[k + 1] += g->start[k];
    uint32_t *fill = xmalloc(sizeof(uint32_t) * (size_t)(ng + 1));
    memcpy(fill, g->start, sizeof(uint32_t) * (size_t)ng);
    for (int c = 0; c < nl; c++) g->mem[fill[g->of[c]]++] = (uint32_t)c;
    free(fill);
    /* centres: the mean of the lists' centroids; each list's distance to it */
    g->cent = xmalloc(sizeof(float) * (size_t)ng * dims);
    g->cnorm = xmalloc(sizeof(float) * (size_t)(ng + 1));
    g->off = xmalloc(sizeof(float) * (size_t)(nl + 1));
    g->R = xcalloc((size_t)ng + 1, sizeof(float));
    double *sum = xmalloc(sizeof(double) * dims);
    for (int k = 0; k < ng; k++) {
        memset(sum, 0, sizeof(double) * dims);
        const uint32_t a = g->start[k], b = g->start[k + 1];
        for (uint32_t i = a; i < b; i++) {
            const float *c = ix->cent + (size_t)g->mem[i] * dims;
            for (uint32_t d = 0; d < dims; d++) sum[d] += c[d];
        }
        float *p = g->cent + (size_t)k * dims;
        for (uint32_t d = 0; d < dims; d++) p[d] = (float)(sum[d] / (double)(b - a));
        g->cnorm[k] = ivf_dotf(p, p, dims);
        for (uint32_t i = a; i < b; i++) {
            const float *c = ix->cent + (size_t)g->mem[i] * dims;
            double d2 = 0;
            for (uint32_t d = 0; d < dims; d++) d2 += ((double)p[d] - c[d]) * ((double)p[d] - c[d]);
            g->off[g->mem[i]] = up(sqrt(d2) * (1 + 1e-6) + 1e-7);
        }
    }
    free(sum);
    g->cent8 = ivf_bytes_make(g->cent, ng, dims, false);
    if (g->cent8) {
        g->cerr8 = xmalloc(sizeof(float) * (size_t)(ng + 1));
        g->cnr = xmalloc(sizeof(float) * (size_t)(ng + 1));
        for (int k = 0; k < ng; k++) {
            g->cerr8[k] = nextafterf((float)ivf_bytes_err(g->cent8, k, g->cent + (size_t)k * dims), INFINITY);
            g->cnr[k] = nextafterf((float)(sqrt((double)g->cnorm[k]) * (1 + 1e-6)), INFINITY);
        }
    }
    ix->groups = g;
    for (int c = 0; c < nl && ix->lists; c++) ivf_groups_raised(ix, (uint32_t)c);
}

void ivf_groups_raised(Ivf *ix, uint32_t c) {
    IvfGroups *g = ix->groups;
    const float r = up((double)g->off[c] + (double)ix->rad[c]);
    if (r > g->R[g->of[c]]) g->R[g->of[c]] = r;
}

int ivf_groups_count(const IvfGroups *g) { return g->n; }

const uint32_t *ivf_groups_lists(const IvfGroups *g, int group, uint32_t *n) {
    *n = g->start[group + 1] - g->start[group];
    return g->mem + g->start[group];
}

double ivf_groups_radius(const IvfGroups *g, int group) { return g->R[group]; }

void ivf_groups_d2(const Ivf *ix, const float *qn, double qq, Arena *a, double *d2lo, double *d2hi) {
    const IvfGroups *g = ix->groups;
    const int n = g->n;
    float *qc = arena_alloc_raw(a, sizeof(float) * (size_t)(n + 4));
    if (!g->cent8) { /* the float products: exact up to their rounding */
        ivf_dots(qn, g->cent, ix->dims, n, qc);
        for (int k = 0; k < n; k++) {
            const double e = ivf_d2_error(qq, g->cnorm[k]), d2 = qq + g->cnorm[k] - 2.0 * qc[k];
            d2lo[k] = d2 - e, d2hi[k] = d2 + e;
        }
        return;
    }
    /* 8 bits, as the pass over the lists' centroids (ivf_search.c center_d2):
     * |q·g − q̃·g̃| ≤ |q − q̃||g| + |q̃||g − g̃|, and the scaling's rounding */
    float step;
    double eq, nqb;
    const uint8_t *q8 = ivf_bytes_query(qn, ix->dims, a, &step);
    ivf_bytes_query_err(qn, ix->dims, q8, step, &eq, &nqb);
    ivf_bytes_dots(g->cent8, q8, step, a, qc);
    const float *restrict cnr = g->cnr, *restrict cerr = g->cerr8, *restrict cnorm = g->cnorm;
    for (int k = 0; k < n; k++) {
        const double nc = cnr[k], ce = cerr[k], cn = cnorm[k];
        const double e = 2.0 * (eq * nc + nqb * ce + 4e-6 * nqb * (nc + ce)) + ivf_d2_error(qq, cn);
        const double d2 = qq + cn - 2.0 * qc[k];
        d2lo[k] = d2 - e, d2hi[k] = d2 + e;
    }
}
