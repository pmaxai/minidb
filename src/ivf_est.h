/* Method ivf_est's statistics (private to ivf_est.c, which uses them for a
 * query, and ivf_est_make.c, which makes them). All vectors are relative
 * to the index's from. */
#ifndef MINIDB_IVF_EST_H
#define MINIDB_IVF_EST_H

#include "ivf_int.h"

enum { NEARS = 6 };
#define Z0 (-4.0f)
#define Z_STEPS 16.0f /* per standard deviation */

enum { KIN_U = 40, KIN_Z = 100 };
#define KIN_STEPS 4.0f /* per standard deviation */

enum { SPREAD_ROWS = 256 }; /* the sample that gives v */

struct IvfEst {
    int nlist;
    uint32_t dims;
    /* the mean of each list's rows: not its centroid when rows were added
     * since the lists were made */
    float *mean;    /* nlist × dims */
    float *mm;      /* |mean|² */
    float *apart;   /* |mean − centroid|² */
    IvfBytes *mean8; /* the means in 8 bits (NULL: no such kernel) */
    float *stat;    /* per list numbers, by S_…, each padded */
    /* a sample of rows, for the query's spread */
    int ns;
    float *vec;     /* ns × dims */
    IvfBytes *vec8;
    float *norm2;
    uint32_t *list;
    float tail[NEARS][IVF_TAIL]; /* share of rows at z ≥ Z0 + i / Z_STEPS */
    float kin[KIN_U][KIN_Z]; /* see ivf_est.c kin_left */
    float off, off2; /* the errors of the short codes' estimates, in units of what they state */
    /* the lists in the index's coarse groups (ivf_est_make.c make_groups;
     * ng 0: none): a query multiplies its means only for the lists of its
     * nearest groups; for the others it takes the least distance a list of
     * the group can have (its distance to the group's mean less the
     * farthest list mean's from it) */
    int ng;
    float *gmean;    /* ng × dims, the mean of its lists' means */
    float *gnorm;    /* |gmean|² */
    float *grad;     /* the farthest of its lists' means from gmean */
    float *gr2;      /* per list: |its mean − its group's mean|² */
    uint32_t *gstart, *gmem; /* group g's lists: gmem[gstart[g] .. gstart[g + 1]) */
};

/* Per list: the rows' mean squared length; 2·√E and its inverse; 1 / E;
 * the number of rows. */
enum { S_OFF, S_SD, S_ISD, S_IE, S_ROWS, NSTAT };

/* 16 floats at a time, with whatever registers the processor has. */
typedef float vf __attribute__((vector_size(64), aligned(4), may_alias));
typedef int vi __attribute__((vector_size(64), aligned(4), may_alias));
#define LANES 16
static inline int est_padded(int n) { return (n + LANES - 1) / LANES * LANES; }
#define load(p) (*(const vf *)(const void *)(p)) /* (a function could not return one everywhere) */

/* Which tail counts, by |q − mean|² / E, for 16 at once. */
static const float near_edge[NEARS - 1] = {1.4f, 2, 2.8f, 4, 5.6f};
static inline void nearness(const vf *ratio, vi *near) {
    *near = (vi){0};
    for (int i = 0; i < NEARS - 1; i++) *near -= *ratio >= near_edge[i];
}

#endif
