/* Column copies: what colcopy.c (the copies, in blocks in table order),
 * colcache.c (filters over them) and ordcopy.c (the
 * same values in the order of an index) share. Not for use elsewhere. */
#ifndef MINIDB_COLCACHE_INT_H
#define MINIDB_COLCACHE_INT_H

#include "cacheset.h"
#include "colcache.h"
#include "computed.h"

/* Blocks of CC_B rows are brought up to date on their own, when a filter
 * first reads them after a change: a scan that stops early (LIMIT) reads
 * only the blocks it reached. */
enum { CC_B = 4096 };
/* The kind of a computed value that cannot be had: not even whether it is NULL. */
enum { CC_UNKNOWN = 5 };

typedef struct ColCache {
    struct ColCache *next;
    CacheSet *cs;      /* whose build lock guards bringing blocks up to date */
    int col;
    Computed *of;      /* not NULL: the values of an expression (col: COMPUTED and up) */
    size_t n, cap;     /* rows covered (t->rows.len when last matched), allocated */
    size_t gap;        /* free places before the first in kind, iv, i8, i16 and rows (rows deleted there) */
    uint8_t *kind;     /* 0 NULL, 1 integer, 2 real, 3 other, 4 text, CC_UNKNOWN */
    int64_t *iv;       /* the integer, the real's bits, or a text's first 8 bytes (TextKey.a) */
    int64_t *i2;       /* TextKey.b; NULL if has_texts is not set, as is … */
    uint32_t *th;      /* TextKey.h */
    bool has_texts;    /* a column of texts, or of any values */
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
    /* A text was read whose first 8 bytes do not tell it (TextKey.one); whose key does not (whole), and that key is
     * one of 16 bytes, or a shorter one with NULs. Atomic: other sessions may read other blocks meanwhile, a block's
     * own texts are in before its bver */
    bool long_text, long_key, nul_key;
    size_t owed;       /* rows tested without the copy (colcache_worth) */
    struct OrdCopy *ord; /* the values again in the order of column indexes (ordcopy.c) */
    int nord;
    struct Memo *memo;   /* answers of colcache_filter whose first term is on this column */
    uint64_t memo_uses;
    struct ColSet *set;  /* its integers (colset.h) */
} ColCache;

/* The last answers of colcache_filter: a search that filters the same way
 * again (another query vector, the same WHERE) takes its rows from here
 * instead of a pass over the column. Only selective filters are kept. */
enum { MEMOS = 4, MEMO_KEY = 1024 };
typedef struct TermKey {
    size_t len;
    char b[MEMO_KEY];
} TermKey;
static inline bool key_add(TermKey *k, const void *p, size_t n) {
    if (n > MEMO_KEY - k->len) return false;
    if (n) memcpy(k->b + k->len, p, n);
    k->len += n;
    return true;
}
/* A term without a tree in a key, */
static inline bool term_key(const NumTerm *t, TermKey *k) {
    const int32_t head[4] = {t->col, (int32_t)t->op, (int32_t)t->k.type, t->k.type == VT_TEXT ? (int32_t)t->k.n : 0};
    if (!key_add(k, head, sizeof head)) return false;
    return t->k.type == VT_NULL || (t->k.type == VT_TEXT ? key_add(k, t->k.u.s, t->k.n) : key_add(k, &t->k.u, 8));
}
/* … and a tree (coltree_make.c). */
bool coltree_key(const struct ColTree *x, TermKey *k);
typedef struct Memo {
    uint64_t version;   /* Table.version (0: empty) */
    Row *const *items;  /* and the table's row array, as a check */
    size_t len, lo, hi, m;
    bool nulls;
    uint64_t used;      /* ColCache.memo_uses when it was last asked for */
    size_t nkey;
    char *key;          /* what the terms ask for (TermKey) */
    uint32_t *out;
} Memo;

static inline size_t cc_nblocks(size_t n) { return (n + CC_B - 1) / CC_B; }

/* The set's copy of a column (NULL: none yet; made: nothing read). Build
 * lock held. */
ColCache *cc_find(CacheSet *cs, int col);
ColCache *cc_new(CacheSet *cs, const Table *t, int col);
/* A copy is worth making for the second query at one table version, once
 * the queries have wanted an eighth of the rows. */
bool cc_pays(uint64_t *want, size_t *want_rows, const Table *t, size_t rows);
void ordcopy_free(ColCache *c);

/* t's copy of a column with a place for every row, of which those read
 * before are up to date (NULL: none to be had), */
ColCache *cc_get(Table *t, int col);
/* … its block b read, */
void cc_block(ColCache *c, const Table *t, size_t b);
/* … and all of a large copy that was never read, on all cores. (No build
 * lock is held.) */
void cc_first_fill(ColCache *c, const Table *t);
/* For lookupfill.c: row r is at place i now, worked out by own; block b's
 * summaries once its rows are read. */
void cc_read(ColCache *c, size_t i, Row *r, ComputedRun *own);
void cc_block_done(ColCache *c, const Table *t, size_t b);
/* Are the copy's texts with the key k (without i2: its first half) all k's? */
static inline bool texts_exact(const ColCache *c, const TextKey *k) {
    if (!c->i2) return k->one && !__atomic_load_n(&c->long_text, __ATOMIC_RELAXED);
    return k->whole && !__atomic_load_n(k->b & 0xff ? &c->long_key : &c->nul_key, __ATOMIC_RELAXED);
}
/* Text i against k: -1 before it, 0 the same, 1 after it, 2: its row knows. */
static inline int text_against(const ColCache *c, size_t i, const TextKey *k) {
    const uint64_t a = (uint64_t)c->iv[i], b = c->i2 ? (uint64_t)c->i2[i] : k->b;
    if (a != k->a) return a < k->a ? -1 : 1;
    if (b != k->b) return b < k->b ? -1 : 1;
    return texts_exact(c, k) ? 0 : 2;
}
/* Is it equal to k? 1, 0, -1: its row knows. */
static inline int text_equals(const ColCache *c, size_t i, const TextKey *k) {
    if ((uint64_t)c->iv[i] != k->a || (c->i2 && ((uint64_t)c->i2[i] != k->b || c->th[i] != k->h))) return 0;
    return (c->i2 ? k->whole : texts_exact(c, k)) ? 1 : -1;
}

/* A comparison whose sides compare as c (value_compare). */
static inline bool op_holds(OpKind op, int c) {
    switch (op) {
    case OP_EQ: return c == 0;
    case OP_NE: return c != 0;
    case OP_LT: return c < 0;
    case OP_LE: return c <= 0;
    case OP_GT: return c > 0;
    default: return c >= 0;
    }
}

#endif
