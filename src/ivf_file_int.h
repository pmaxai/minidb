/* What the searches in a stored index share (ivf_file.c, ivf_file_sure.c). */
#ifndef MINIDB_IVF_FILE_INT_H
#define MINIDB_IVF_FILE_INT_H

#include "ivf_file.h"
#include "ivf_int.h"

struct IvfFile {
    PageNo root;
    uint32_t dims;
    bool l2;
    int nlist;
    uint64_t total;   /* members */
    uint64_t at_ids;  /* where the rowids start */
    uint32_t *start;  /* nlist + 1: each list's first member */
    float *radius;
    float *cent, *cnorm; /* read when needed */
    bool flat;        /* … ivf_flat of them */
    uint64_t none, nzero; /* rows without a distance, those of them with a vector of zeros */
    uint64_t at_cent;
    /* with IVF_EST_MAGIC: where the statistics and the codes start, bytes
     * per member of these; est and from: read when needed */
    uint64_t at_est, at_codes;
    size_t stride, stride2;
    IvfEst *est;
    float *from;
};

typedef struct IvfNear { /* the k smallest distances: a max-heap once full */
    double *h;
    size_t n, k;
} IvfNear;
void ivf_near_add(IvfNear *t, double d);

/* Reads the centroids, for what needs all of them. */
bool ivf_file_centroids(IvfFile *f, Pager *p);
bool ivf_in_sorted(const int64_t *v, size_t n, int64_t x);
/* Half the squared distance of the k-th row so far, a little more. */
float ivf_file_half(const IvfFile *f, const IvfNear *top);
/* List c's place in the order, as in ivf_search (ivf_search.c) and with its slack. */
IvfOrder ivf_file_order(const IvfFile *f, const float *qn, double qq, int c);
/* The members [*m0, *m1) of the list o whose distance r to its centroid does
 * not exclude them, too. */
void ivf_file_annulus(const IvfFile *f, const IvfOrder *o, double kth, const float *r, uint32_t *m0, uint32_t *m1);
/* The second codes of the members which[0 .. n) (ascending) of the list whose
 * second codes start at from, one after the other. */
bool ivf_file_codes2(const IvfFile *f, Pager *p, uint64_t from, const uint32_t *which, uint32_t n, uint8_t *out);

/* ivf_file_search by the codes (ivf_file_has_est). */
bool ivf_sure_search(IvfFile *f, Pager *p, const float *q, uint32_t dims, size_t k, const int64_t *known, size_t nknown,
                     const double *kd, size_t nkd, const IvfRowTest *test, size_t max_rows, Arena *a, IvfStats *st);

#endif
