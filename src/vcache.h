/* Compact copies of a VECTOR column for scans (area vector_scan, method
 * sq8): per row int8 codes of the vector (unit-normalized for cosine),
 * the scale to read them back and the exact norm of what the codes miss,
 * so that every distance has a rigorous [lower, upper] bound computed
 * from a quarter of the bytes. A top-k scan keeps only the rows whose
 * lower bound can reach the k-th upper bound and computes their exact
 * distances (vecscan.c): the answer is the f32 scan's.
 *
 * The copy is built on first use and kept in the Table (Table.vcache);
 * rows are matched by position and Row pointer, so appended rows cost
 * only their own codes.
 *
 * Ownership: the Table owns its caches (vcache_free_all in table_free). */
#ifndef MINIDB_VCACHE_H
#define MINIDB_VCACHE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "catalog.h"

typedef struct VCache VCache;

/* The cache of t.col for the metric (cosine unless l2), built or brought
 * up to date now; NULL when some row has no usable vector (NULL, zero
 * for cosine, wrong size) or the column is not a vector column. */
VCache *vcache_get(Table *t, int col, bool l2);
void vcache_free_all(Table *t);
/* The cache of t.col if one was built before (brought up to date now),
 * else NULL: nothing is built. */
VCache *vcache_peek(Table *t, int col, bool l2);

/* A query prepared for per-row bounds (vcache_bound); free with
 * vcache_query_free. False if q is unusable. */
typedef struct VcQuery {
    const VCache *vc;
    int16_t *q;
    double qinv, eq, qn2;
} VcQuery;
bool vcache_query(const VCache *vc, const float *q, uint32_t dims, VcQuery *out);
void vcache_query_free(VcQuery *vq);
/* lb ≤ distance(row pos, q) ≤ ub (the same bounds as vcache_bounds). */
void vcache_bound(const VcQuery *vq, uint32_t pos, float *lb, float *ub);
/* Row pos's codes (for prefetching). */
const void *vcache_codes(const VCache *vc, uint32_t pos);

/* lb[i] ≤ distance(row pos[i], q) ≤ ub[i] for i < m (q as given, dims
 * long), on all cores. False if q is unusable (zero for cosine). */
bool vcache_bounds(const VCache *vc, const float *q, uint32_t dims, const uint32_t *pos, size_t m, float *lb,
                   float *ub);

#endif
