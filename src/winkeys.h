/* The rows of a window sorted (window.c): by a number per key and row that
 * says where its value stands among the others, so that neither the sort nor
 * the search for partitions and equal rows compares values. */
#ifndef MINIDB_WINKEYS_H
#define MINIDB_WINKEYS_H

#include "select_int.h"

enum { WE_PEERS = 1, WE_PART = 2 };

typedef struct WinOrder {
    uint32_t *idx;   /* the n rows, in the window's order */
    uint8_t *edge;   /* per place in it, and one behind the last: WE_PART: a partition starts here;
                      * WE_PEERS: rows with other ORDER BY values (each partition starts with both) */
    const Value *by; /* per row, the value of the last term, for RANGE n PRECEDING; NULL: not wanted */
} WinOrder;

/* The n rows, which are in the order `before`, by the window's nk terms
 * (PARTITION BY, then ORDER BY); equal ones stay as they are. In ctx's arena. */
bool win_order(EvalCtx *ctx, const WindowSpec *win, const OrderTerm *terms, const WinRow *rows, size_t n, const uint32_t *before, WinOrder *o);

/* e's value for each row, if it is a plain column; else NULL. */
const Value *win_column(const EvalCtx *ctx, const Expr *e, const WinRow *rows, size_t n);

static inline void win_set(EvalCtx *ctx, const WinRow *r) {
    ctx->row = r->row;
    ctx->rowid = r->rowid;
    ctx->agg_vals = r->agg;
}

#endif
