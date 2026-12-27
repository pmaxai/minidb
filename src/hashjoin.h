/* Joins without a usable index: one or more equalities between an expression of the
 * level's table and one of earlier levels (or a constant) whose lookup an
 * index cannot do (a column without one, a conversion on its side, a
 * collation, an expression) goes through a hash table of the level's rows,
 * made the second time the level starts. A bucket may hold rows of other
 * values: ON is applied to each as ever. The rows come in table order.
 *
 * Ownership: everything lives in the statement arena, for one scan. */
#ifndef MINIDB_HASHJOIN_H
#define MINIDB_HASHJOIN_H

#include "exec_int.h"

typedef struct JoinHash JoinHash;

/* own = key: may it be looked up so? */
bool join_hash_usable(const Expr *own, const Expr *key);
/* nulls: NULLs are equal (own IS key). */
JoinHash *join_hash_new(Arena *a, const Expr *own, const Expr *key, int coll, bool nulls);
/* Before its first use: this has to hold as well (it is one that is in it
 * already: nothing changes; so many more than KEYS_MOST: neither). */
void join_hash_also(JoinHash *h, const Expr *own, const Expr *key, int coll, bool nulls);
/* The number of its equalities; the own side of number i. */
int join_hash_keys(const JoinHash *h);
const Expr *join_hash_own(const JoinHash *h, int i);
/* Before its first use: each bucket's rows come in the order of this list
 * of all positions, not in table order. */
void join_hash_ordered(JoinHash *h, const uint32_t *order);
/* The positions of the rows of level k that can satisfy it for the earlier
 * levels' current rows; false: all have to be looked at. */
bool join_hash_rows(Scan *sc, int k, JoinHash *h, const uint32_t **pos, size_t *n);

#endif
