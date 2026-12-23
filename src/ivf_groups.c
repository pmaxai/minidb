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
 * leader within tau, else it leads a new group; tau = 3 × the median
 * distance of a list to its nearest list. That finds the clusters when
 * most of them have several lists; when they have one each, or the data
 * has none, the groups come out as wide as they are apart, and there are
 * none then (the middle group's lists must lie within a quarter of the way
 * to the next group). A search that had to score most lists anyway tells
 * (ivf_groups_used), and after 64 searches most of which did, the next
 * 1024 go without the groups.
 * Not in the file: made again when the index is loaded.
 * MINIDB_IVF_GROUPS=0 switches them off (on: as without the variable);
 * another number is the least number of lists an index must have to get
 * groups (256; small ones for tests, which then also use them where they
 * save nothing: ivf_est_groups.c). */
#include "ivf_int.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "util.h"

struct IvfGroups {
    int n;
    uint32_t dims;
    float *cent, *cnorm;   /* n × dims centres, |g|² */
    IvfBytes *cent8;       /* … in 8 bits (NULL: the floats are multiplied), with */
    float *cerr8, *cnr;    /* each one's rounding error and |g|, rounded up */
    uint32_t *start, *mem; /* group g's lists: mem[start[g] .. start[g + 1]) */
    uint32_t *of;          /* list → group */
    float *off;            /* list → |centroid − its group's centre|, rounded up */
    float *R;              /* group → the largest off + radius of its lists, rounded up */
    /* searches judged (ivf_groups_used): how many, how many of them gained
     * nothing, and the verdict (read and written without a lock: a count
     * lost between threads changes nothing) */
    struct IvfGroupsUse {
        uint32_t seen, costly;
        uint32_t rest;     /* searches still to go without the groups */
    } use[2];              /* of the exact walk, and of the estimate (ivf_est_groups.c) */
};

enum { LISTS_LEAST = 256, JUDGE = 64, REST = 1024 };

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

/* MINIDB_IVF_GROUPS: the least number of lists (0: no groups; not set, on,
 * or ab (vindex.c): LISTS_LEAST). *given: a number was. */
static int lists_least(bool *given) {
    const char *env = getenv("MINIDB_IVF_GROUPS");
    *given = env && *env && strcmp(env, "ab") != 0 && strcmp(env, "on") != 0;
    return *given ? atoi(env) : LISTS_LEAST;
}

bool ivf_groups_any_size(void) {
    bool given;
    return lists_least(&given) > 0 && given;
}

void ivf_groups_make(Ivf *ix) {
    ivf_groups_free(ix->groups);
    ix->groups = NULL;
    ivf_est_groups(ix); /* (what the estimate knew of the old ones goes) */
    bool given;
    const int least = lists_least(&given);
    if (least <= 0 || !ix->coarse || ix->nlist < least) return;
    const int nl = ix->nlist;
    const uint32_t dims = ix->dims;
    /* tau: from how near each list's nearest list of its coarse group is */
    float *near = xmalloc(sizeof(float) * (size_t)(nl + 1));
    int nnear = 0;
    for (int cg = 0; cg < ix->ncoarse; cg++) {
        const uint32_t a = ix->gstart[cg], b = ix->gstart[cg + 1];
        for (uint32_t i = a; i < b && b - a > 1; i++) {
            double best = INFINITY;
            for (uint32_t j = a; j < b; j++) {
                if (j == i) continue;
                const double d2 = dist2(ix, ix->gmem[i], ix->gmem[j]);
                if (d2 < best) best = d2;
            }
            near[nnear++] = (float)sqrt(best);
        }
    }
    if (nnear < least / 2 || nnear < 2) {
        free(near);
        return;
    }
    qsort(near, (size_t)nnear, sizeof *near, by_float);
    /* (1M bench rows, exact searches with WHERE cat = 7, CPU per search without
     * groups 87 us; with 1.5: 53, 2: 66, 2.5: 58, 3: 40, 4: 39) */
    const double tau = 3.0 * near[nnear / 2];
    free(near);
    /* leaders */
    IvfGroups *g = xcalloc(1, sizeof *g);
    g->of = xmalloc(sizeof(uint32_t) * (size_t)(nl + 1));
    uint32_t *lead = xmalloc(sizeof(uint32_t) * (size_t)(nl + 1));
    int *span = xmalloc(sizeof(int) * (size_t)(nl + 1) * 2); /* by group: the first and the last group of its coarse group */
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
        for (int k = first; k < ng; k++) span[2 * k] = first, span[2 * k + 1] = ng - 1;
    }
    free(lead);
    if (ng * 4 > nl * 3) { /* (hardly any list has a neighbour: little to gain) */
        free(span);
        ivf_groups_free(g);
        return;
    }
    g->n = ng;
    g->dims = dims;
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
    /* are the groups clusters? Each one's width (its farthest list) against
     * the way to the nearest other group of its coarse group */
    float *ratio = xmalloc(sizeof(float) * (size_t)(ng + 1));
    int nr = 0;
    for (int k = 0; k < ng; k++) {
        double gap2 = INFINITY, width = 0;
        const float *p = g->cent + (size_t)k * dims;
        for (int o = span[2 * k]; o <= span[2 * k + 1]; o++) {
            if (o == k) continue;
            const double d2 = (double)g->cnorm[k] + g->cnorm[o] - 2.0 * ivf_dotf(p, g->cent + (size_t)o * dims, dims);
            if (d2 < gap2) gap2 = d2;
        }
        for (uint32_t i = g->start[k]; i < g->start[k + 1]; i++) width = g->off[g->mem[i]] > width ? g->off[g->mem[i]] : width;
        if (gap2 < INFINITY) ratio[nr++] = (float)(width / sqrt(gap2 > 1e-30 ? gap2 : 1e-30));
    }
    free(span);
    qsort(ratio, (size_t)nr, sizeof *ratio, by_float);
    const bool clusters = nr > 0 && ratio[nr / 2] <= 0.25f;
    free(ratio);
    if (!clusters) {
        ivf_groups_free(g);
        return;
    }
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
    ivf_est_groups(ix);
}

void ivf_groups_raised(Ivf *ix, uint32_t c) {
    IvfGroups *g = ix->groups;
    const float r = up((double)g->off[c] + (double)ix->rad[c]);
    if (r > g->R[g->of[c]]) g->R[g->of[c]] = r;
}

int ivf_groups_count(const IvfGroups *g) { return g->n; }

bool ivf_groups_pay(IvfGroups *g, int kind) {
    struct IvfGroupsUse *u = &g->use[kind];
    uint32_t rest = __atomic_load_n(&u->rest, __ATOMIC_RELAXED);
    if (!rest) return true;
    __atomic_store_n(&u->rest, rest - 1, __ATOMIC_RELAXED);
    return false;
}

void ivf_groups_used(IvfGroups *g, int kind, int nlist, long scored) {
    struct IvfGroupsUse *u = &g->use[kind];
    const uint32_t seen = __atomic_add_fetch(&u->seen, 1, __ATOMIC_RELAXED);
    if ((long)g->n + scored > (long)nlist * 9 / 10) __atomic_add_fetch(&u->costly, 1, __ATOMIC_RELAXED);
    if (seen < JUDGE) return;
    if (__atomic_load_n(&u->costly, __ATOMIC_RELAXED) > JUDGE * 3 / 4) __atomic_store_n(&u->rest, REST, __ATOMIC_RELAXED);
    __atomic_store_n(&u->seen, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&u->costly, 0, __ATOMIC_RELAXED);
}

const uint32_t *ivf_groups_lists(const IvfGroups *g, int group, uint32_t *n) {
    *n = g->start[group + 1] - g->start[group];
    return g->mem + g->start[group];
}

double ivf_groups_radius(const IvfGroups *g, int group) { return g->R[group]; }

int ivf_groups_of(const IvfGroups *g, uint32_t list) { return (int)g->of[list]; }

const float *ivf_groups_centre(const IvfGroups *g, int group) { return g->cent + (size_t)group * g->dims; }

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
