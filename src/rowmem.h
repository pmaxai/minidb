/* Where rows live.
 *
 * A row made by a statement is a malloc'd block. Rows read from a file in
 * bulk, and all rows beyond the memory limit (bigmem.h), lie one after the
 * other in chunks of 2 MB; a chunk goes when its last row does. The row
 * tells which (Row.chunked), so whoever drops the last reference
 * (row_unref) need not know. */
#ifndef MINIDB_ROWMEM_H
#define MINIDB_ROWMEM_H

#include "catalog.h"

/* Fills chunks with the rows of one load; {0} to start. */
typedef struct RowBulk {
    struct RowChunk *cur;
    size_t at;     /* next free byte in cur */
    size_t taken;  /* rows put into cur */
    size_t heap;   /* bytes of the first rows: a small table gets no chunk */
} RowBulk;

/* Room for a row of n bytes; chunked is set, the rest is not. */
Row *row_space(size_t n);
Row *row_bulk_space(RowBulk *b, size_t n);
void row_bulk_end(RowBulk *b);

#endif
