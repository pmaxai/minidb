/* Vector index method `ivf` (area vector_index): an inverted file of
 * clusters over one VECTOR column, searched exactly.
 *
 * Build: k-means (about √n clusters, a few Lloyd rounds on a sample) over
 * the vectors (unit-normalized for cosine, where the distance is a
 * monotone function of the L2 distance of unit vectors); every row goes
 * to its nearest centroid; each list knows its radius (the largest
 * distance of a member to the centroid).
 *
 * Search: lists in order of the lower bound d(q, c) − radius (triangle
 * inequality); members are tested with the caller's filter, their exact
 * distances (the SQL functions' values) kept in a top-k heap; the scan
 * stops when the next bound exceeds the k-th distance. The candidates
 * are every scanned row within the k-th distance (ties included), so the
 * answer is the flat scan's.
 *
 * Upkeep: entries are keyed by rowid (table rows are in rowid order) and
 * hold the Row pointer seen; when Table.version changes, a merge walk
 * places new rows, re-places changed ones and drops missing ones.
 *
 * Ownership: an Ivf is malloc'd and owned by its VecIndex (vindex.c);
 * candidate arrays are in the caller's arena. Not thread-safe. */
#ifndef MINIDB_IVF_H
#define MINIDB_IVF_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "arena.h"
#include "catalog.h"

typedef struct Ivf Ivf;

/* Builds an index over column col of t (cosine unless l2); nlist 0 =
 * automatic. NULL if the column has no usable vector. */
Ivf *ivf_build(const Table *t, int col, bool l2, int nlist);
void ivf_free(Ivf *ix);

/* Brings ix up to date with t's rows (cheap when t did not change). */
void ivf_sync(Ivf *ix, const Table *t, int col);

/* Row filter for a search: true if the row at position pos is kept;
 * *err set (and false) to abandon the search. */
typedef bool (*IvfKeep)(void *ud, uint32_t pos, bool *err);

typedef struct IvfStats {
    size_t lists, lists_scanned, rows_tested;
} IvfStats;

/* The positions (ascending) of every kept row whose distance to q is at
 * most the k-th smallest among kept rows (ties included). False when the
 * index cannot answer exactly (rows with NULL, zero or wrong-sized
 * vectors exist, a filter error): the caller scans instead. */
/* vq (may be NULL): int8 bounds of the table's rows (vcache.h); a member
 * whose lower bound exceeds the current k-th distance is skipped without
 * reading its row. */
struct VcQuery;
bool ivf_search(Ivf *ix, const Table *t, int col, const float *q, uint32_t dims, size_t k, IvfKeep keep, void *ud,
                Arena *a, uint32_t **pos, size_t *n, IvfStats *st, const struct VcQuery *vq);

#endif
