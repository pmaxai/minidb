/* The rows of a table and how versions of a table share them.
 *
 * Table.rows is an array of Row pointers, read directly everywhere. Who
 * owns it is Table.rb:
 *  - NULL: the table alone. The array and one reference per row are its.
 *  - a RowBuf: several versions of the table (a transaction's copy, the
 *    committed one, a reader's older one) may read the same array.
 *    table_clone shares in O(1); a version sees rows [0, rows.len), and
 *    the newest one appends in place behind what the others see. Any
 *    other change needs an array of its own (rows_writable): a copy of
 *    the pointers whose RowBuf keeps the one it was copied from alive
 *    (parent) instead of taking a reference on every row, so that a
 *    single changed row does not touch a million others. Rows that left
 *    stay until the chain of parents is given up (rows_fork takes real
 *    references again when it has grown long).
 *
 * Changing rows: call rows_writable first, then replace, remove
 * (rows_remove) or reorder pointers (or rows_own when they are only
 * replaced by rows_set and removed by rows_remove: the next version of a
 * large table is made quicker), calling rows_put for each row put in
 * (the table takes over the caller's reference) and rows_gone for each row
 * taken out. The array may begin some places before rows.items
 * (Table.rows_gap): only rows.c allocates and frees it.
 * Appending: rows_push alone.
 *
 * Threads: one thread changes a table lineage at a time (the holder of
 * the write lock); others may read their versions and free them. */
#ifndef MINIDB_ROWS_H
#define MINIDB_ROWS_H

#include "catalog.h"

/* to (no rows yet) gets from's rows. */
void rows_share(Table *from, Table *to);
void rows_writable(Table *t);
void rows_own(Table *t);
void rows_set(Table *t, size_t i, Row *r);
void rows_put(Table *t, Row *r);
void rows_gone(Table *t, Row *r);
/* Closes the places pos[0 … n) (ascending) of rows that are gone: the
 * fewer of the rows before and after them move. */
void rows_remove(Table *t, const size_t *pos, size_t n);
void rows_push(Table *t, Row *r);
/* Room for n rows in a writable array. */
void rows_reserve(Table *t, size_t n);
/* Lets go of all rows (the table is empty then). */
void rows_free(Table *t);

#endif
