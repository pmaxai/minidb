/* The nearest rows of a table still in the file without an index that says
 * where they are: all its vectors are read where they lie in the mapped
 * pages, by as many threads as there are, and nothing else of the rows is
 * kept (ORDER BY 1 - distance LIMIT 1000, a table without a vector index).
 *
 * Ownership: the last result is the session's (Db.nears), also for the next
 * search from the same vector that wants no more of them. */
#ifndef MINIDB_FILENEAR_H
#define MINIDB_FILENEAR_H

#include "exec_int.h"

typedef struct FileNear {
    double d;
    int64_t id;
} FileNear;

typedef struct FileNears {
    FileNear *at; /* nearest first */
    size_t n;
    bool all;     /* there are no more with a distance */
    size_t none, nzero; /* rows without a distance; those with a vector of zeros */
    bool charged; /* (by who uses it: cold_charge, for the pass over the table) */
    /* of which search */
    uint64_t gen;
    uint32_t root, dims;
    int col;
    bool l2;
    float *q;
    size_t k;
    double below;
} FileNears;

/* The rows of t whose column col is at most `below` from q, but no farther than
 * the k-th of them (k 0: all), by the metric (cosine, or l2); the last result
 * will do if it has `least` of them (k 0: 0). NULL: more than
 * `most` of them, vectors of other sizes, a damaged file, or the table should
 * rather be read into memory by now (cold_stream_pays). */
const FileNears *file_nears(Db *db, Table *t, int col, bool l2, const float *q, uint32_t dims, size_t least, size_t k, double below, size_t most, Arena *a);
void file_nears_free(FileNears *f);

#endif
