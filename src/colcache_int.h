/* Column copies: what colcopy.c (the copies, in blocks in table order),
 * colcache.c (filters over them) and ordcopy.c (the
 * same values in the order of an index) share. Not for use elsewhere. */
#ifndef MINIDB_COLCACHE_INT_H
#define MINIDB_COLCACHE_INT_H

#include "cacheset.h"
#include "colcache.h"

/* Blocks of CC_B rows are brought up to date on their own, when a filter
 * first reads them after a change: a scan that stops early (LIMIT) reads
 * only the blocks it reached. */
enum { CC_B = 4096 };

typedef struct ColCache {
    struct ColCache *next;
    CacheSet *cs;      /* whose build lock guards bringing blocks up to date */
    int col;
    size_t n, cap;     /* rows covered (t->rows.len when last matched), allocated */
    size_t gap;        /* free places before the first in kind, iv, i8, i16 and rows (rows deleted there) */
    uint8_t *kind;     /* 0 NULL, 1 integer, 2 real, 3 other, 4 text */
    int64_t *iv;       /* the integer, or the real's bits */
    Row **rows;        /* the row each position held when read (a reference) */
    uint64_t *bver;    /* per block: Table.version it was read at (UINT64_MAX: never, or
                          its summaries are to be made again: its rows changed) */
    uint32_t *bnonint; /* per block: 0 if every row's kind is 1 */
    int8_t *i8;        /* the integer when it fits in a byte (else 0) */
    uint8_t *bsmall;   /* per block: every row's integer fits in i8 (and bnonint == 0) */
    int16_t *i16;      /* the integer when it fits in 16 bits (else 0) */
    uint8_t *bmed;     /* per block: every row's integer fits in i16 (and bnonint == 0) */
    uint64_t want;     /* colcache_view_cheap found it stale at Table.version want - 1 (0 = never) */
    size_t want_rows;  /* … wanted for so many rows since */
    uint64_t aligned;  /* Table.version whose deleted rows were taken out (cc_close_gaps) */
    uint64_t sorted_at; /* Table.version + 1 at which sorted was found (0: never) */
    bool sorted;       /* every value an integer, in ascending order (colcache_view_sorted) */
    bool long_text;    /* a text was read whose prefix is not all of it (text_whole); atomic: other sessions
                        * may read other blocks meanwhile, a block's own texts are in before its bver */
    size_t owed;       /* rows tested without the copy (colcache_worth) */
    struct OrdCopy *ord; /* the values again in the order of column indexes (ordcopy.c) */
    int nord;
    struct Memo *memo;   /* answers of colcache_filter whose first term is on this column */
} ColCache;

/* The last answers of colcache_filter: a search that filters the same way
 * again (another query vector, the same WHERE) takes its rows from here
 * instead of a pass over the column. Only selective filters are kept. */
enum { MEMOS = 4, MEMO_TERMS = 8 };
typedef struct Memo {
    uint64_t version;   /* Table.version (0: empty) */
    Row *const *items;  /* and the table's row array, as a check */
    size_t len, lo, hi, m;
    bool nulls;
    int n;
    NumTerm nt[MEMO_TERMS];
    uint32_t *out;
} Memo;

static inline size_t cc_nblocks(size_t n) { return (n + CC_B - 1) / CC_B; }

/* The set's copy of a column (NULL: none yet; made: nothing read). Build
 * lock held. */
ColCache *cc_find(CacheSet *cs, int col);
ColCache *cc_new(CacheSet *cs, int col);
/* A copy is worth making for the second query at one table version, once
 * the queries have wanted an eighth of the rows. */
bool cc_pays(uint64_t *want, size_t *want_rows, const Table *t, size_t rows);
void ordcopy_free(ColCache *c);

/* t's copy of a column with a place for every row, of which those read
 * before are up to date (NULL: none to be had), */
ColCache *cc_get(Table *t, int col);
/* … its block b read, */
void cc_block(ColCache *c, const Table *t, size_t b);
/* … and all of a large copy that was never read, on all cores. */
void cc_first_fill(ColCache *c, const Table *t);
static inline bool has_long_text(const ColCache *c) { return __atomic_load_n(&c->long_text, __ATOMIC_RELAXED); }

#endif
