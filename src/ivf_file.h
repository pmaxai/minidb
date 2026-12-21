/* The data of an ivf index in the database file (blob.h): the centroids
 * and, per list, the rowids of its members and their distances to the
 * centroid, in ascending order. The vectors themselves are the table's.
 *
 * Bytes: u32 IVF_FILE_MAGIC, dims, l2, nlist; i64 members, i64 rows
 * without a usable vector; per list u32 members, f32 radius; the
 * centroids (f32, nlist × dims); all members' rowids (i64), list after
 * list; their distances (f32).
 *
 * Two uses: a search in a process that has not read the table reads the
 * centroids, the lists near the query and the rows that can be among the
 * first k (ivf_file_search); a process that has the table in memory makes
 * its index from the stored one instead of clustering again
 * (ivf_file_load).
 *
 * Which rows changed since the index was stored is told by the caller:
 * members among them are left out, the rows themselves are tested one by
 * one (search) or placed anew (load).
 *
 * Ownership: an IvfFile is freed by ivf_file_free. */
#ifndef MINIDB_IVF_FILE_H
#define MINIDB_IVF_FILE_H

#include "ivf.h"
#include "pager.h"
#include "strbuf.h"

/* False on processors the format is not for (big-endian). */
bool ivf_encode(const Ivf *ix, StrBuf *sb);

typedef struct IvfFile IvfFile;
/* The head of the data at root; NULL if it is damaged. */
IvfFile *ivf_file_open(Pager *p, PageNo root, uint64_t len);
void ivf_file_free(IvfFile *f);

/* A row for the search: its distance to the query and whether the filter
 * keeps it. */
typedef struct IvfRowTest {
    /* the distance of row rowid; false: there is no such row (any more), or
     * *stop set: give up (an error, a vector that cannot be compared) */
    bool (*dist)(void *ud, int64_t rowid, double *d, bool *stop);
    /* the last row asked for is among the k nearest so far: kept if it
     * passes the filter */
    bool (*keep)(void *ud, double d, bool *stop);
    void *ud;
} IvfRowTest;

/* Calls test for the rows that can be among the k nearest to q, nearest
 * lists first; known: rowids (ascending) that were tested before and count
 * with their distances kd[0 .. nkd) kept ones. Exact: every row within the
 * k-th distance is tested, unless it returns false: it gave up, after at
 * most max_rows rows (the query is far from every list, the filter keeps
 * too few). */
bool ivf_file_search(const IvfFile *f, Pager *p, const float *q, uint32_t dims, size_t k, const int64_t *known,
                     size_t nknown, const double *kd, size_t nkd, const IvfRowTest *test, size_t max_rows, Arena *a,
                     IvfStats *st);

/* An index over t's column col from the stored one; changed: rowids
 * (ascending) that differ from what was stored; codes as in ivf_build.
 * NULL if damaged. */
Ivf *ivf_file_load(const IvfFile *f, Pager *p, const Table *t, int col, const int64_t *changed, size_t nchanged,
                   bool codes);

#endif
