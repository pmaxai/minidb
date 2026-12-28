/* The rows of a query held back until it is known that they are its result
 * (guess.c, nearcap.c, groupbest.c). */
#ifndef MINIDB_ROWHOLD_H
#define MINIDB_ROWHOLD_H

#include "exec_int.h"

typedef struct RowHold {
    RowSink sink; /* takes them */
    RowSink *to;
    Arena *a;
    VEC(const Value *) rows; /* their values in a */
    int ncols;
} RowHold;

/* begin() of h->sink tells `to` of the columns, whose number it is given
 * then, or here. */
void row_hold(RowHold *h, RowSink *to, Arena *a, int ncols);
/* The rows to `to`: false as from its row(). They are gone then. */
bool row_hold_give(RowHold *h);
void row_hold_free(RowHold *h);

#endif
