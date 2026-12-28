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
    float *way;     /* cosine: which way a list lies, by W_…, each padded (NULL: L2, or read from the file) */
    IvfBytes *mean8; /* the means in 8 bits (NULL: no such kernel) */
    float *stat;    /* per list numbers, by S_…, each padded */
    /* a sample of rows, for the query's spread */
    int ns;
    float *vec;     /* ns × dims */
    IvfBytes *vec8;
    /* … and each of them less the mean of its list (ns × dims; rel8: in 8
     * bits, NULL without that kernel): a query's spread from one product a
     * row, without the products with those lists' means. NULL: not made
     * (MINIDB_IVF_SAMPLE=lists, or an estimate read from the file): the two
     * products with vec and the means then */
    float *rel;
    IvfBytes *rel8;
    float *norm2;
    uint32_t *list;
    float tail[NEARS][IVF_TAIL]; /* share of rows at z ≥ Z0 + i / Z_STEPS */
    float kin[KIN_U][KIN_Z]; /* see ivf_est.c kin_left */
    float off, off2; /* the errors of the short codes' estimates, in units of what they state */
    struct EstGroups *grp; /* what the index's groups of lists mean here (ivf_est_groups.c); NULL: none */
};

/* Per list: the rows' mean squared length; 2·√E and its inverse; 1 / E;
 * the number of rows. */
enum { S_OFF, S_SD, S_ISD, S_IE, S_ROWS, NSTAT };
/* … the mean (as the index sees the rows, not relative to Ivf.from) · from, 1 / its length; cosine
 * and sine of its angle with the centroid. */
enum { W_FROM, W_INV, W_COS, W_SIN, NWAY };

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

/* A query's numbers of 16 lists (IvfEstQuery: mid, isd, key, left, near)
 * from its products p with their means and their statistics; qq = |q|², sv
 * = √v. One function for the pass over all lists and for the lists of a
 * group opened later, so that both give the same numbers. */
static inline void est_numbers(const float *p_, const float *off, const float *sd, const float *isd, const float *ie,
                               const float *rows, const float *mm, float qq, float sv, float share, float *mid_,
                               float *isd_, float *key_, float *left_, int *near_) {
    vf p = load(p_), ratio = (qq + load(mm) - 2 * p) * load(ie), mid = qq + load(off) - 2 * p;
    vi near;
    nearness(&ratio, &near);
    *(vf *)(void *)mid_ = mid;
    *(vf *)(void *)isd_ = load(isd) / sv;
    *(vf *)(void *)key_ = mid - 2.5f * sv * load(sd); /* where its nearest rows are likely to be */
    *(vf *)(void *)left_ = load(rows) * share;
    *(vi *)(void *)near_ = near;
}

/* ---- groups of lists (ivf_groups.c) in the estimate: ivf_est_groups.c ---- */

/* Per group of the index, for bounds of its lists' numbers: */
typedef struct EstGroups {
    const struct IvfGroups *of; /* the groups these were made for */
    int n;
    float *rho;     /* the largest distance of a list's mean to the group's centre (rounded up) */
    float *min_e;   /* the least E (mean squared distance of a list's rows to their mean) */
    float *min_isd, *max_sd; /* of the lists' S_ISD and S_SD */
    float *max_nm, *max_err; /* the largest |mean| and, in 8 bits, |mean − mean as stored| */
    float *rows;    /* of all its lists */
    float rows_max; /* the most rows a group has */
    double rows_all; /* … and all groups together */
    float tmax[IVF_TAIL]; /* the largest of the tails at each z */
    /* the lists of the sample rows, each once: a query needs their products
     * at once (spread); their means in 8 bits side by side (smean8: rows of
     * IvfEst.mean8 again, NULL without that), and each list's place there */
    uint32_t *slist;
    int nslist;
    IvfBytes *smean8;
    int *spos;      /* by list: its place in slist, -1: not there */
    /* (all four only when a query may need them: no IvfEst.rel, or both
     * ways are timed; lists_too: groups save enough even with them) */
    bool lists_too;
} EstGroups;
void est_groups_free(EstGroups *g);
void est_groups_stats(Ivf *ix);        /* after the lists' statistics changed */
void est_groups_moved(Ivf *ix, int c); /* after list c's mean changed */

/* A query that goes by groups (IvfEstQuery.tree). By group: */
typedef struct EstTree {
    const Ivf *ix;
    const IvfEst *e;
    Arena *a;
    const float *q;    /* relative to ix->from */
    const uint8_t *q8; /* … in 8 bits (NULL: the float products) */
    float step, qq, sv, share;
    float *qc;         /* by list: the product with its mean, where made */
    float *gkey;       /* no key of its lists is below this; +∞: opened */
    float *gmid, *gisd; /* nor a mid, nor an isd */
    float *gkk;        /* its lists' share in kin_left is nothing while the first key is not above this */
    float *gdk;        /* its lists hold next to nothing of the rows within D while D is not above this */
    float gmin;        /* the least of gkey */
    float dseen;       /* the groups that distances up to this need are open */
    int ng, closed;
    int nkin;          /* groups not opened that may count for kin_left (-1: not counted yet) */
    /* the blocks of LANES lists that hold a list of an opened group, a bit
     * each: only these have numbers in the query's arrays, and its loops go
     * over these alone (est_blocks; all: every block, after open_all) */
    uint64_t *mask;
    bool all;
} EstTree;
/* NULL: every block. */
static inline const uint64_t *est_blocks(const IvfEstQuery *s) { return !s->tree ? s->live : !s->tree->all ? s->tree->mask : NULL; }
/* The first block at or after list c (a multiple of LANES) that the loops
 * go over; n (the lists, padded) or more: none. */
static inline int est_block_from(const uint64_t *mask, int c, int n) {
    if (!mask) return c;
    for (int b = c / LANES, nb = n / LANES; b < nb;) {
        const uint64_t w = mask[b / 64] >> (b % 64);
        if (w) return (b + __builtin_ctzll(w)) * LANES;
        b = (b / 64 + 1) * 64;
    }
    return n;
}
/* The products of the sample rows' lists into qc (before the spread). */
void est_tree_sample(const IvfEst *e, const float *q, const uint8_t *q8, float step, float *qc, Arena *a);
/* Begins s->tree (the arrays of s are made, sv is known): every list as if
 * read, then the groups whose lists may hold the first key. */
void est_tree_begin(IvfEstQuery *s, const Ivf *ix, const float *qn, double nn, const float *q, const uint8_t *q8,
                    float step, float qq, float sv, float *qc, Arena *a);
/* Opens the groups that may hold the least key; returns that key's list. */
int est_tree_key(IvfEstQuery *s);
/* The list of the least key among the groups opened, after opening those
 * that may hold a lesser one and count for kin_left. */
int est_tree_near(IvfEstQuery *s);
/* Whether a group not opened may hold a key below list c's. */
bool est_tree_before(const IvfEstQuery *s, int c);
/* Opens groups until those left hold next to nothing within the squared distance D. */
void est_tree_settle(IvfEstQuery *s, double D);
/* Opens the groups that may have a list at z-bin `bin` or below for the
 * squared distance D; false: there was none. */
bool est_tree_bins(IvfEstQuery *s, double D, int bin);
/* The list of the least key (ivf_est.c). */
int est_least_key(const IvfEstQuery *s);
/* The numbers of all lists from their products qc, as a query without groups has them. */
void est_fill_all(IvfEstQuery *s, const float *qc, float qq, float sv, float share);

#endif
