/* The nodes of condition trees: coltree_make.c makes them, coltree.c tests
 * rows by them. */
#ifndef MINIDB_COLTREE_INT_H
#define MINIDB_COLTREE_INT_H

#include "colcache_int.h"
#include "coltree.h"

#include <math.h>

enum { NODES = 32, LIST_FEW = 12, BITS_MOST = 1 << 22 };

/* The values of an IN list as the copies hold them. */
typedef struct TreeList {
    int nint, ntext;
    const int64_t *ints;    /* ascending; numbers without a fraction are here */
    const uint64_t *bits;   /* … as bits from ints[0] on, if they lie close together (NULL: not) */
    int nreal;
    const double *reals;    /* ascending */
    const TextKey *texts;   /* ascending */
    const uint64_t *hashed[2]; /* more than a few texts: a bit for each text's hash_bits bits of hash, by a, or by a and b (columns that have both); NULL: none */
    int hash_bits;
    bool null;              /* a NULL is among them: no other value is known to be none of them */
    bool none;              /* there are no values at all */
    bool set;               /* the bits are all that is known: ints has the least and the greatest (colset.h) */
    const struct TextSet *held; /* … or it has these texts alone (textset.h) */
} TreeList;

typedef struct TreeNode {
    enum { TN_TERM, TN_LIST, TN_AND, TN_OR, TN_NOT } kind;
    int slot;              /* TN_TERM, TN_LIST: its column among the tree's */
    NumTerm t;             /* TN_TERM */
    int64_t mod;           /* … on column % mod (0: on the column) */
    TreeList list;
    const struct TreeNode *a, *b;
} TreeNode;

/* Texts by their keys (qsort, bsearch). */
static inline int by_key(const void *a, const void *b) {
    const TextKey *x = a, *y = b;
    if (x->a != y->a) return x->a > y->a ? 1 : -1;
    return x->b != y->b ? (x->b > y->b ? 1 : -1) : (x->h > y->h) - (x->h < y->h);
}

/* v is an integer, as an INTEGER or a REAL without a fraction. */
static inline bool whole_number(Value v, int64_t *i) {
    if (v.type == VT_INT) return *i = v.u.i, true;
    if (!(v.u.r >= -9223372036854775808.0 && v.u.r < 9223372036854775808.0) || v.u.r != trunc(v.u.r)) return false;
    return *i = (int64_t)v.u.r, true;
}

/* The bits of a text's key that TreeList.hashed is asked by. */
static inline uint64_t key_hash_bits(uint64_t a, uint64_t b, int bits) { return ((a ^ (b * 0xC2B2AE3D27D4EB4FULL)) * 0x9E3779B97F4A7C15ULL) >> (64 - bits); }

#endif
