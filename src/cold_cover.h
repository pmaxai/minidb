/* A pass over a table in the file that reads no more than the first two
 * columns of an index: their values come from the index's data
 * (colidx_file.h), a tenth of the bytes. The rows are in rowid order, as
 * those of a pass over the table, and rows changed since the data was
 * stored are read from the table. Only values that their 8-byte prefixes
 * tell in full are taken from there: integers in columns that hold no
 * other numbers, texts of up to 7 bytes; one other value and the table is
 * read as usual. */
#ifndef MINIDB_COLD_COVER_H
#define MINIDB_COLD_COVER_H

#include "cold_int.h"

typedef struct ColdCover ColdCover;

/* use[c]: column c of t is read. NULL: no index will do. */
ColdCover *cold_cover_open(Db *db, const Table *t, const uint8_t *use);
/* How many columns (col[0], col[1]) the rows are sorted by. */
int cold_cover_sorted(const ColdCover *c, int *col);
/* The rowid of row i (< t->root_rows), and its values into vals (of the
 * columns the index has); a text of up to 7 bytes in text[0], text[1]. */
int64_t cold_cover_row(const ColdCover *c, size_t i, Value *vals, char (*text)[8]);
/* The columns want (and the rowid's) of the rows need->ids, where an index has
 * them all: *need gets them as entries (Need.in), without the ids that no row
 * has. False: that is not so. In a. */
bool cold_cover_ids(Db *db, const Table *t, Need *need, Arena *a);
const char *cold_cover_name(const ColdCover *c);
void cold_cover_free(ColdCover *c);
/* An index in the file begins with col, and no row changed since. */
bool cold_cover_ready(Db *db, const Table *t, int col);

#endif
