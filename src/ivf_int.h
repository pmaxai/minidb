/* Internals shared by ivf.c (kernels, k-means build, assignment,
 * upkeep) and ivf_search.c (the exact clustered search): the index
 * layout and the kernels both use. */
#ifndef MINIDB_IVF_INT_H
#define MINIDB_IVF_INT_H

#include "ivf.h"

#include "cacheset.h"
#include "ivf_bits.h"
#include "vcache.h"

#include <math.h>
#include <stdbool.h>
#include <stdint.h>

typedef struct IvfEntry {
    int64_t rowid;
    Row *row;        /* the row seen at the last sync (rows are immutable; a
                        reference is held, so its address cannot come back
                        as another row) */
    uint32_t pos;    /* its position in t->rows then (= its index in ent) */
    uint32_t list;   /* UINT32_MAX: no usable vector */
    float r;         /* distance to its list's centroid */
} IvfEntry;

/* Members sorted by their distance to the centroid: a query at distance
 * D from the centroid can only be within K of members with r in
 * [D − K, D + K] (triangle inequality), found by binary search. */
/* A member's numbers for its int8 bound (vcache_row, without the codes). */
typedef struct CopyRow {
    float inv, err;
    int32_t csum;
    double norm2;
} CopyRow;

typedef struct IvfList {
    uint32_t *ent;   /* entry indices */
    float *r;        /* their distances to the centroid, ascending */
    uint32_t n, cap;
    double radius;   /* largest member distance to the centroid */
    float r2;        /* mean of r² */
    /* the members' int8 codes (and numbers) from the column's copy, in
     * member order: a query's bound loop reads them in sequence instead
     * of one scattered row after another; cok false = stale (membership
     * or order changed), rebuilt when a query next reads the list */
    int8_t *cc;
    CopyRow *crow;
    uint32_t ccap;
    bool cok;
    /* the members' 1-bit codes (ivf_bits.h) in member order, at a cache
     * line's start in the block bits_mem; NULL: the index has none */
    uint8_t *bits;
    void *bits_mem;
} IvfList;

struct Ivf {
    uint32_t dims;
    bool l2;
    int nlist;
    float *cent;     /* nlist × dims (unit length for cosine) */
    float *cnorm;    /* |c|² per centroid */
    /* search: the centroids in bf16 (rows of dpad, zero padded) and each
     * one's rounding error |c − bf16(c)| (rounded up); NULL without
     * AVX-512 BF16. Half the bytes of cent: the query's pass over all
     * centroids is bound by reading them (L3), and they now stay in L2 */
    uint16_t *cent16;
    float *cerr;
    uint32_t dpad;
    IvfList *lists;
    /* coarse groups of centroids, to place rows quickly: a row goes to the
     * nearest centroid of its PROBE nearest groups (any list is correct:
     * the radii cover whatever lands in a list) */
    int ncoarse;
    float *coarse;   /* ncoarse × dims */
    uint32_t *gstart; /* group g's centroids: gmem[gstart[g] .. gstart[g + 1]) */
    uint32_t *gmem;
    IvfEntry *ent;   /* by rowid */
    size_t nent;
    uint64_t version;
    size_t nrows;
    size_t nbad;     /* rows without a usable vector (NULL, zero, wrong size) */
    CacheSet *cset;  /* the set it is in, whose build lock guards the lists'
                        code copies made on the way (NULL: none) */
    /* ivf_probe calibration (ivf_calib.c): curve[d * (cmax + 1) + p] = share
     * of the depth-d neighbours (d: 10, 100, 1000) in the nearest p lists */
    float *curve;
    int cmax;        /* probes measured (≤ nlist) */
    size_t cal_rows; /* table rows when calibrated (0 = never) */
    /* ivf_est: see "The estimate" below; NULL: not made (yet), or not to
     * be had (est_rows says for how many entries it was tried) */
    struct IvfEst *est;
    size_t est_rows;
    size_t stride;   /* bytes of a member's 1-bit code (0: no codes) */
};

enum { IVF_DEPTHS = 3 };
extern const size_t ivf_depths[IVF_DEPTHS];
/* The centroids' squared distances to the (normalized) query qn, as the
 * search orders lists (ivf_search.c). */
void ivf_center_d2(const Ivf *ix, const float *qn, Arena *a, double *d2);
/* Approximate search's candidate lists: those of the query's nearest
 * coarse groups, nearest centroid first (*lists, their squared distances
 * *d2s, in a); -1 when the index has too few groups (all lists then). */
int ivf_probe_lists(const Ivf *ix, const float *qn, Arena *a, int **lists, double **d2s);

/* A list on a search's way: */
typedef struct IvfOrder {
    double lb;       /* lower bound of its distances, in the metric */
    double dlo, dhi; /* the L2 distance of the query to the centroid is in [dlo, dhi] */
    int list;
} IvfOrder;
/* A row can only be within kth of the query (in the metric) if its
 * distance to a centroid differs from the query's (at most dhi) by no
 * more than this. The slack covers the rounding of the distances
 * compared: about 1e-8 absolute in a computed cosine distance, 1e-7 of
 * their size in the others. */
static inline double ivf_reach(bool l2, double kth, double dhi) {
    double d = l2 ? kth : sqrt(2 * (kth + 3e-8));
    return d * (1 + 2e-6) + 1e-6 * dhi + 1e-4;
}
/* The error of |q|² + |c|² − 2 q·c computed from f32 products. */
static inline double ivf_d2_error(double qq, double cc) { return 1e-6 * (qq + cc); }
/* The estimate (method ivf_est, ivf_est.c): how many of the nearest rows
 * are likely to be in lists not read yet. A search reads the lists in the
 * order of ivf_est_key and stops when that is below the share its recall
 * target allows. */
enum { IVF_TAIL = 384, IVF_EST_ROWS = 8192 /* fewer entries: exact */ };
typedef struct IvfEst IvfEst;
/* Makes ix->est from ix's entries (column col; the lists are filled). */
void ivf_est_make(Ivf *ix, int col);
void ivf_est_free(IvfEst *e);

typedef struct IvfEstList {
    float mid; /* squared distance of the query to the mean of its rows */
    float isd; /* 1 / the standard deviation of its rows' around that */
    float n;   /* its rows, times the share a filter keeps */
    int near;  /* how near the query is to the centroid, against its rows (0: as near) */
} IvfEstList;
typedef struct IvfEstQuery {
    const IvfEst *e;
    IvfEstList *list;
    int *read, nread, nlist;
    double k, limit, share, miss;
} IvfEstQuery;
/* qn, |qn|² = qq, its products with the centroids qc (and qn in bf16, or
 * NULL); all in a. */
void ivf_est_begin(IvfEstQuery *s, const Ivf *ix, const float *qn, const uint16_t *qb, double qq, const float *qc,
                   size_t k, const IvfMode *mode, Arena *a);
double ivf_est_key(const IvfEstQuery *s, int list);
void ivf_est_read(IvfEstQuery *s, int list); /* its rows were tested */
/* Whether the lists ord[0 .. nord) can be left out, when the k-th nearest
 * row so far is at the squared distance D. */
bool ivf_est_enough(const IvfEstQuery *s, const IvfOrder *ord, int nord, double D);
/* How many of its errors to allow a 1-bit estimate (ivf_bits.h). */
double ivf_est_errors(const IvfEstQuery *s);
/* About how many rows the whole search has to read (D: the k-th nearest
 * is within that, squared). */
size_t ivf_est_rows(const IvfEstQuery *s, double D);

void ivf_ord_heapify(IvfOrder *h, int n); /* min-heap on lb */
IvfOrder ivf_ord_pop(IvfOrder *h, int *n);
void ivf_heap_down(double *h, size_t n, size_t i); /* max-heap */
/* The query as the index sees it (unit length for cosine); false: zero. */
bool ivf_query(bool l2, const float *q, uint32_t dims, float *qn);
/* An index with these centroids (copied) and empty lists, no entries. */
Ivf *ivf_shell(uint32_t dims, bool l2, int nlist, const float *cent);
/* Puts the entries todo[0 .. n) into their nearest lists and makes the
 * lists from all entries' list numbers (and the members' 1-bit codes if
 * stride is set). */
void ivf_place(Ivf *ix, const Table *t, int col, const uint32_t *todo, size_t n);

void ivf_pick(void); /* chooses the kernels (once) */
/* f32 dot product (chosen by the processor; set when an index is built). */
extern float (*ivf_dotf)(const float *, const float *, uint32_t);
void ivf_dot4(const float *x, const float *const c[4], uint32_t n, float out[4]);
/* out[i] = x · row i of the n rows (of dims floats each) at m; out has
 * room for n rounded up to 4. */
void ivf_dots(const float *x, const float *m, uint32_t dims, int n, float *out);
/* The query's products with all centroids into qc (room for nlist + 4);
 * returns it in bf16 if that was used (NULL: f32), with its rounding
 * error and norm in *err and *norm (may be NULL). */
const uint16_t *ivf_center_dots(const Ivf *ix, const float *qn, Arena *a, float *qc, double *err, double *norm);
/* The row's vector as the index sees it (unit length for cosine) in out;
 * false if it has none usable. */
bool ivf_row_vec(const Row *r, int col, uint32_t dims, bool l2, float *out);
uint32_t ivf_nearest(const Ivf *ix, const float *x, const float *cnorm);
void ivf_bf16_row(const float *x, uint32_t n, uint32_t pad, uint16_t *out, double *err, double *norm);
void ivf_dots_bf16(const uint16_t *q, const uint16_t *C, uint32_t pad, int n, float *out);
void ivf_list_copy(IvfList *L, const VCache *vc, uint32_t d);

#endif
