/* The first rows by an expression with one distance in it that no search
 * bounds, ORDER BY 0.7 * (1 - distance) + 0.3 * boost DESC LIMIT 10: each row's
 * value is a + b * distance with a and b of its own, so the bounds of the
 * distance by the vectors' int8 copies (vcache.h) are bounds of the value. Only
 * the rows that may be among the first are left to the scan, for which the
 * distance itself is worked out. (Statement memory only.) */
#ifndef MINIDB_COLBOUNDS_H
#define MINIDB_COLBOUNDS_H

#include "exec_int.h"

/* sc, a scan of one table not started yet, visits only rows that may be among
 * the first k by e in by's direction (their equals, too), of the m rows ix (NULL:
 * those from `from` on). False: nothing done. */
bool scan_by_bounds(Scan *sc, const Expr *e, const OrderTerm *by, const uint32_t *ix, size_t from, size_t m, size_t k);

#endif
