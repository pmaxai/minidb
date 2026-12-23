/* Join levels found by several columns of an index: b.x = a.x AND b.y = a.y
 * (AND b.z < a.z) over an index on (x, y, z). Everything lives in the
 * statement arena. */
#ifndef MINIDB_JOINKEYS_H
#define MINIDB_JOINKEYS_H

#include "colindex.h"
#include "exec_int.h"

typedef struct KeyedLevel KeyedLevel;

/* The index of level k's table that the conditions on it find rows by with
 * two columns or more (or one more than col alone would: NULL else). */
KeyedLevel *keyed_level_find(Scan *sc, int k, const Expr *where, int col);
/* The rows for the current rows of the levels before; false: not known in
 * this round (an error the conditions will report, no index yet). */
bool keyed_level_rows(Scan *sc, int k, KeyedLevel *p, const uint32_t **list, size_t *n);
/* The terms that hold for every row it finds (Scan.by_paths). */
uint32_t keyed_level_bits(const Scan *sc, const KeyedLevel *p);
void keyed_level_note(Scan *sc, int k, const KeyedLevel *p, const char *outer);

#endif
