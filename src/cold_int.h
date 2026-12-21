/* Shared by the parts of cold.h: cold.c (stand-ins, which rows a one-table
 * scan needs), cold_join.c, cold_stream.c, cold_write.c. */
#ifndef MINIDB_COLD_INT_H
#define MINIDB_COLD_INT_H

#include "cold.h"
#include "rowmem.h"

/* The rows a query needs, as positions [from, from + n) in t's tree
 * or as rowids. */
typedef struct Need {
    uint64_t from, n;
    const int64_t *ids;
    int nids;
    bool ends; /* the first and the last row */
    int col;   /* >= 0: an index on this column could tell, but the file has none */
} Need;

/* What finding one row costs, in rows read one after the other while the
 * whole table is read. */
uint64_t cold_descent(Db *db, const Table *t);
/* Rows as they lie in the file into a stand-in (cold_fill_row as BtVisit,
 * with the Fill); in the end table_touch(to). */
typedef struct Fill {
    Table *to;
    Arena a;
    Value *vals;
    RowBulk bulk;
} Fill;
void cold_fill_begin(Fill *f, Table *to);
bool cold_fill_row(void *ud, int64_t rowid, const uint8_t *data, uint32_t len);
void cold_fill_end(Fill *f);
/* The needed rows of t into the stand-in to. */
bool cold_read(Db *db, const Table *t, Table *to, const Need *need);
/* Which rows of the one source's table t can matter, given WHERE (bound)
 * and the scan's limits; false: not known, or too many. *ok = false: the
 * file is damaged. */
bool cold_find_need(Scan *sc, const Table *t, const Expr *where, Need *need, bool *ok);
/* Sorts ids and leaves each once; returns how many. */
int cold_unique_ids(int64_t *ids, size_t n);
/* The rows whose value in col lies in one of the ranges (and perhaps a
 * few others) by the index in the file, as rowids in a; false: too many,
 * or no index (*missing: it is declared, but not stored). */
bool cold_index_rows(Db *db, Arena *a, const Table *t, int col, const KeyRange *r, int n, Need *need, bool *missing);
/* Source k is read whole after all, and takes the place of its stand-in;
 * false with the error set when the file cannot be read. */
bool cold_give_way(Scan *sc, int k);
/* Sets the error of a damaged file; returns false. */
bool cold_unreadable(Scan *sc);

/* cold_join.c: fills the stand-ins among several sources. */
bool cold_fill_join(Scan *sc, const Expr *where);

/* cold_stream.c: rows from … from + n − 1 of t pass through to. */
bool cold_stream_start(Scan *sc, Table *t, Table *to, uint64_t from, uint64_t n);
void cold_stream_end(Table *to);
/* Is that cheaper than reading t into memory? */
bool cold_stream_pays(Db *db, const Table *t);

#endif
