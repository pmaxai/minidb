/* Join levels found by several columns of an index: b.x = a.x AND b.y = a.y
 * (AND b.z < a.z) over an index on (x, y, z); or by an index with values of
 * its own (xvals.h): lower(b.x) = a.x. Everything lives in the
 * statement arena. */
#ifndef MINIDB_JOINKEYS_H
#define MINIDB_JOINKEYS_H

#include "colindex.h"
#include "exec_int.h"

typedef struct KeyedLevel KeyedLevel;

/* The index of level k's table that the conditions on it find rows by with
 * several columns, bounds behind them, expressions, or another collation
 * than BINARY; NULL if none does better than a declared index on column col
 * alone (-1: there is no such index). */
KeyedLevel *keyed_level_find(Scan *sc, int k, const Expr *where, int col);
/* … by the condition w alone. */
KeyedLevel *keyed_level_for(Scan *sc, int k, const Expr *w, int col);
/* The rows for the current rows of the levels before; false: not known in
 * this round (an error the conditions will report, no index yet). */
bool keyed_level_rows(Scan *sc, int k, KeyedLevel *p, const uint32_t **list, size_t *n);
/* What the index's first column is looked up by. */
const Expr *keyed_level_first(const KeyedLevel *p);
/* Are they the same rows for all of them? */
bool keyed_level_fixed(const KeyedLevel *p);
/* The terms that hold for every row it finds (Scan.by_paths). */
uint32_t keyed_level_bits(const Scan *sc, const KeyedLevel *p);
void keyed_level_describe(const Scan *sc, int k, const KeyedLevel *p, char *buf, size_t size);
void keyed_level_note(Scan *sc, int k, const KeyedLevel *p, const char *outer);

#endif
