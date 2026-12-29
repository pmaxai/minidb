/* Private to the posting index (fts_index.h): fts_index.c answers queries,
 * fts_build.c makes the index and keeps it up to date.
 * Rows are known by their slots (rowslots.h). */
#ifndef MINIDB_FTS_INDEX_INT_H
#define MINIDB_FTS_INDEX_INT_H

#include "fts_index.h"

#include "cacheset.h"
#include "hashmap.h"
#include "rowslots.h"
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
 * both words. */
typedef struct PairPost {
    uint32_t n, cap;
    uint32_t *pos;
    uint16_t *tf;
} PairPost;

/* Every pair at once: those of term a are first[a] … first[a + 1] − 1, the
 * later terms ascending in second; the rows of pair i are pos[start[i]] …
 * pos[start[i + 1] − 1]. Terms from nterms on came later. */
typedef struct AllPairs {
    uint32_t nterms;
    uint32_t *first, *second, *start, *pos;
    uint16_t *tf;
} AllPairs;

typedef struct FtsPairs {
    /* pairs with a list of their own: those that phrases asked for before
     * `all` was made, then those that changed since: (a << 32 | b) + 1 →
     * lists[] (open addressing, 0 = empty) */
    uint64_t *key;
    uint32_t *val;
    size_t cap, n;
    VEC(PairPost) lists;
    AllPairs *all; /* NULL: not made */
    uint64_t work; /* what finding pairs one by one has cost, in ns */
    size_t base;   /* words of the rows that were there when the index was made */
} FtsPairs;

/* An index whose words are read from the file as they are asked for
 * (fts_cold.h). */
typedef struct FtsCold FtsCold;
/* The id of words nobody asked for in its rows (no term's). */
#define FTS_OTHER (UINT32_MAX - 2)

struct FtsIndex {
    FtsCold *cold;     /* not NULL: such a one (terms, byid, sorted, ntok, the pointer map; the rest is empty) */
    uint64_t ver;
    RowSlots slots;    /* the indexed rows */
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
    VEC(uint16_t) len; /* a slot's words in all columns (at most 65535 noted; 0: dead) */
    uint16_t longest;  /* the largest of them there ever was */
    /* row values pointer → slot (open addressing, 0 = empty) */
    /* the rows of a stand-in that have no values (fts_cold.c): one after the
     * other, the slot behind each one's block_cols values */
    char *block;
    size_t block_len;
    int block_cols;
    uintptr_t *mkey;
    uint32_t *mval;
    size_t mcap;
    FtsPairs pairs;    /* neighbours */
};

static inline size_t fts_map_slot(const FtsIndex *ix, uintptr_t key) {
    uint64_t h = (uint64_t)key * 0x9E3779B97F4A7C15ull;
    return (size_t)(h >> 20) & (ix->mcap - 1);
}
/* The pair index (MINIDB_FTS_PAIRS=0: without it, for measurements). */
bool fts_pairs_on(void);
/* The rows of a right before b: false if they are not known (a cold index
 * whose file makes no sense, counts too large). Finds them if need be. */
bool fts_pair_find(FtsIndex *ix, uint32_t a, uint32_t b, const uint32_t **pos, const uint16_t **tf, size_t *n);
/* … all at once: pos and tf (malloc'd, room for n + 1) are the index's from
 * here on. */
void fts_pair_put(FtsIndex *ix, uint32_t a, uint32_t b, uint32_t *pos, uint16_t *tf, uint32_t n);
/* Upkeep, one row after the other: a is right before b (once more) in slot
 * s; slot s goes. Nothing to do while no pairs are kept. */
static inline bool fts_pairs_kept(const FtsPairs *p) { return p->n || p->all; }
void fts_pair_add(FtsIndex *ix, uint32_t a, uint32_t b, uint32_t s);
void fts_pair_drop(FtsIndex *ix, uint32_t a, uint32_t b, uint32_t s);
void fts_pairs_free(FtsPairs *p);
/* Slot s out of a list (it may be gone already); fts_list_count, below: one
 * more of slot s in it (room for one more entry). */
void fts_list_drop(uint32_t *pos, uint16_t *tf, uint32_t *n, uint32_t s);
/* The first of the n slots in pos that is not below s. */
uint32_t fts_list_find(const uint32_t *pos, uint32_t n, uint32_t s);
/* The postings of the words a term stands for: *n of them at the
 * returned place (a prefix: in the order of their bytes). */
Posting *const *fts_term_postings(FtsIndex *ix, const FqTerm *t, size_t *n, Arena *a);
/* The pointer map: room for n rows, one more. */
void fts_map_reserve(FtsIndex *ix, size_t n);
void fts_map_put(FtsIndex *ix, uintptr_t key, uint32_t val);
/* A number for FtsIndex.serial that no index had yet. */
uint64_t fts_new_serial(void);
/* ix (new, empty) made from the index stored in the file, f, whose rows
 * are t's (it was stored at t's generation); false: not so, or the data
 * is damaged (ix stays empty). */
struct FtsFile;
bool fts_build_from(FtsIndex *ix, const Table *t, const struct FtsFile *f);
/* The set's index, brought up to date with t. */
FtsIndex *fts_index_sync(CacheSet *cs, const Table *t, Arena *a);

/* (fts_list_count's rare case) */
void fts_list_insert(FtsIndex *ix, uint32_t *pos, uint16_t *tf, uint32_t *n, uint32_t s);
static inline void fts_list_count(FtsIndex *ix, uint32_t *pos, uint16_t *tf, uint32_t *n, uint32_t s) {
    if (*n && pos[*n - 1] >= s) {
        fts_list_insert(ix, pos, tf, n, s);
    } else { /* (rows come in order when there are many) */
        pos[*n] = s;
        tf[(*n)++] = 1;
    }
}


#endif
