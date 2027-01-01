/* Compact copies of a VECTOR column for scans (area vector_scan, method
 * sq8): per row int8 codes of the vector (unit-normalized for cosine),
 * the scale to read them back and the exact norm of what the codes miss,
 * so that every distance has a rigorous [lower, upper] bound computed
 * from a quarter of the bytes. A top-k scan keeps only the rows whose
 * lower bound can reach the k-th upper bound and computes their exact
 * distances (vecscan.c): the answer is the f32 scan's.
 *
 * The copy is built on first use and kept in the table's cache set;
 * rows are matched by position and Row pointer, so appended rows cost
 * only their own codes.
 *
 * Ownership: the CacheSet owns the copies (cacheset.h). */
#ifndef MINIDB_VCACHE_H
#define MINIDB_VCACHE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "catalog.h"

typedef struct VCache VCache;

/* The cache of t.col for the metric (cosine unless l2), built or brought
 * up to date now; NULL when some row has a vector it has no bounds for
 * (another size, huge values) or the column is not a vector column. Rows
 * without a distance (NULL, zero for cosine) have no codes: vcache_split. */
VCache *vcache_get(Table *t, int col, bool l2);
void vcache_free_all(VCache *first); /* (a set's list) */
/* The cache of t.col if one was built before (brought up to date now),
 * else NULL: nothing is built. */
VCache *vcache_peek(Table *t, int col, bool l2);
/* How many rows have no distance. */
size_t vcache_none(const VCache *vc);
/* Of the rows pos[0 .. m) those without one go to none (m entries of
 * room), the others stay, both in order; returns how many stay. Ask no
 * bounds for the rows without. */
size_t vcache_split(const VCache *vc, uint32_t *pos, size_t m, uint32_t *none);

/* A query prepared for per-row bounds (vcache_bound); free with
 * vcache_query_free. False if q is unusable. */
typedef struct VcQuery {
    const VCache *vc;
    int16_t *q;
    uint8_t *qb; /* VNNI: q's high bytes + 128, then its low bytes (each padded to 64) */
    int8_t *q4;  /* 4-bit copy: q = 256·h + l as signed bytes, h then l (pad4 each) */
    int64_t qsum;
    double qinv, eq, qn2;
} VcQuery;
bool vcache_query(const VCache *vc, const float *q, uint32_t dims, VcQuery *out);
void vcache_query_free(VcQuery *vq);
/* … in the arena: not to be freed. */
bool vcache_query_in(const VCache *vc, const float *q, uint32_t dims, Arena *a, VcQuery *out);
/* lb ≤ distance(row pos, q) ≤ ub (the same bounds as vcache_bounds). */
void vcache_bound(const VcQuery *vq, uint32_t pos, float *lb, float *ub);
/* Row pos's int8 codes (pointing into the cache: copy them) and its
 * numbers, for copies kept in another order (ivf's per-list copies). A
 * row's codes depend only on its vector. */
typedef struct VcRow {
    const int8_t *codes;
    float inv, err;
    int32_t csum;
    double norm2;
} VcRow;
void vcache_row(const VCache *vc, uint32_t pos, VcRow *out);
/* vcache_bound for a row given by a copy of its codes and numbers (the
 * same bounds). */
void vcache_bound_copy(const VcQuery *vq, const int8_t *codes, const VcRow *r, float *lb, float *ub);
/* The same row's bounds from more that is known of what its codes miss, e =
 * the vector − codes·inv, along some direction u of unit length: r->err is
 * the length of e's part across u (rounded up), t = e·u; the query (of unit
 * length for cosine, as given for l2) has `along` = q·u of its length along
 * u and no more than `across` across. At most as wide as vcache_bound_copy's
 * when across ≤ |q| (ivf's method centred: u is a list's centroid). */
void vcache_bound_centred(const VcQuery *vq, const int8_t *codes, const VcRow *r, double t, double along, double across,
                          float *lb, float *ub);
/* Row pos's codes (for prefetching). */
const void *vcache_codes(const VCache *vc, uint32_t pos);
/* Prefetches everything vcache_bound reads for row pos (all lines of its
 * codes and its scale, error and code sum). */
void vcache_prefetch(const VCache *vc, uint32_t pos);

/* lb[i] ≤ distance(row pos[i], q) ≤ ub[i] for i < m (q as given, dims
 * long), on all cores. False if q is unusable (zero for cosine). */
bool vcache_bounds(const VCache *vc, const float *q, uint32_t dims, const uint32_t *pos, size_t m, float *lb,
                   float *ub);
void vcache_bounds_by(const VcQuery *vq, const uint32_t *pos, size_t m, float *lb, float *ub);

/* The rows among pos[0 … m) that can be among the k nearest to q
 * (0 < k < m): those whose lower bound reaches the k-th smallest upper
 * bound, in their order in pos, into out (m entries of room); returns
 * how many, or (size_t)-1 if q is unusable. With the 4-bit copy (VNNI
 * processors), *n4 rows were first tested by their 4-bit bounds and
 * *kept4 of them went on to the int8 bounds. */
size_t vcache_candidates(const VCache *vc, const float *q, uint32_t dims, const uint32_t *pos, size_t m, size_t k,
                         uint32_t *out, size_t *n4, size_t *kept4);
/* The same for the rows that can be as near as below. */
size_t vcache_below(const VCache *vc, const float *q, uint32_t dims, const uint32_t *pos, size_t m, double below, uint32_t *out);

#endif
