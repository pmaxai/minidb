/* Joins without a usable index: an equality between an expression of the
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
/* Before its first use: each bucket's rows come in the order of this list
 * of all positions, not in table order. */
void join_hash_ordered(JoinHash *h, const uint32_t *order);
/* The positions of the rows of level k that can satisfy it for the earlier
 * levels' current rows; false: all have to be looked at. */
bool join_hash_rows(Scan *sc, int k, JoinHash *h, const uint32_t **pos, size_t *n);

#endif
