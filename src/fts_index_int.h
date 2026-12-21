/* Private to the posting index (fts_index.h): fts_index.c answers queries,
 * fts_build.c makes the index and keeps it up to date.
 *
 * Rows are known by slots: numbers given in the order of the table's rows
 * that stay the same when other rows are deleted (the slot is dead then).
 * As long as no slot is dead, a row's slot is its position. */
#ifndef MINIDB_FTS_INDEX_INT_H
#define MINIDB_FTS_INDEX_INT_H

#include "fts_index.h"

#include "cacheset.h"
#include "hashmap.h"
#include "util.h"

typedef struct Posting {
    uint32_t *pos;  /* slots, ascending */
    uint16_t *tf;   /* per row: the term's count (saturates: FtsIndex.tf_full) */
    uint32_t n, cap;
    uint32_t id;
    uint32_t len;   /* term bytes */
    char key[];     /* the term (not terminated) */
} Posting;

/* Rows holding term a right before term b (in one column), with how
 * often: 2-word phrases read these instead of testing every row with
 * both words. Most pairs occur in one or two rows: those stay inline. */
typedef struct PairPost {
    uint32_t n, cap;     /* cap 0: rows in r/t (n ≤ 2) */
    uint32_t r[2];
    uint16_t t[2];
    uint32_t *pos;
    uint16_t *tf;
} PairPost;

struct FtsIndex {
    uint64_t ver;
    size_t nslots, nlive; /* rows known, and of them still in the table */
    uint64_t serial;   /* changes whenever terms or rows change */
    int ncols;
    HashMap terms;     /* term → Posting* */
    VEC(Posting *) byid;
    CacheSet *cset;    /* the set it is in (its build lock) */
    Posting **sorted;  /* by term bytes, for prefix queries (lazy) */
    size_t nsorted;
    int64_t ntok;      /* of the live rows */
    bool tf_full;      /* some count reached UINT16_MAX */
    /* forward index: column c of row r is ids[cs[r * (ncols + 1) + c] ..
     * cs[… + c + 1]); a changed row's tokens are added at the end */
    VEC(uint32_t) ids;
    VEC(size_t) cs;
    Row **rows;        /* the indexed rows, each with a reference held (NULL: dead) */
    size_t rows_cap;
    VEC(uint32_t) dead; /* dead slots, ascending */
    /* row values pointer → slot (open addressing, 0 = empty) */
    uintptr_t *mkey;
    uint32_t *mval;
    size_t mcap;
    /* adjacent pairs: (a << 32 | b) + 1 → pairs[] index (0 = empty) */
    uint64_t *pkey;
    uint32_t *pval;
    size_t pcap, pn;
    VEC(PairPost) pairs;
};

static inline size_t fts_map_slot(const FtsIndex *ix, uintptr_t key) {
    uint64_t h = (uint64_t)key * 0x9E3779B97F4A7C15ull;
    return (size_t)(h >> 20) & (ix->mcap - 1);
}
static inline size_t fts_pair_slot(const FtsIndex *ix, uint64_t key) {
    uint64_t h = key * 0x9E3779B97F4A7C15ull;
    return (size_t)(h >> 23) & (ix->pcap - 1);
}
/* The pair index (MINIDB_FTS_PAIRS=0: without it, for measurements). */
bool fts_pairs_on(void);
/* The set's index, brought up to date with t. */
FtsIndex *fts_index_sync(CacheSet *cs, const Table *t, Arena *a);

#endif
