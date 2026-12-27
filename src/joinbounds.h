/* The other conditions of a join level that compare a column of its own
 * with a value of the levels before: b.day BETWEEN a.day - 7 AND a.day where
 * b.cust = a.cust finds the rows. Their other side is worked out once when
 * the level starts, and the rows found are tested by the column's copy
 * (colcache.h) before any of them is looked at. ON and WHERE are still
 * applied to those that are left, unless the copy tells for sure. Everything lives in the statement arena. */
#ifndef MINIDB_JOINBOUNDS_H
#define MINIDB_JOINBOUNDS_H

#include "access_int.h"

typedef struct LevelBounds LevelBounds;

/* Those of level k that p does not look up; NULL: none. */
LevelBounds *level_bounds_find(Scan *sc, int k, const Expr *where, const LevelPath *p);
/* Leaves the rows of p's current round that may pass, in their order; false:
 * a condition may still fail for some of them. */
bool level_bounds_apply(Scan *sc, int k, LevelBounds *b, LevelPath *p);
/* The terms that hold for all of them if it says true (Scan.by_bounds). */
uint32_t level_bounds_bits(const Scan *sc, const LevelBounds *b);

#endif
