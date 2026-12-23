/* Shared by the parts of cold.h: cold.c (stand-ins, which rows a one-table
 * scan needs), cold_join.c, cold_stream.c, cold_write.c. */
#ifndef MINIDB_COLD_INT_H
#define MINIDB_COLD_INT_H

#include "cold.h"
#include "colidx_file.h"
#include "ixpick_int.h"
#include "rowmem.h"

/* The rows a query needs, as positions [from, from + n) in t's tree
 * or as rowids. */
typedef struct Need {
    uint64_t from, n;
    const int64_t *ids;
    int nids;
    bool ends; /* the first and the last row */
    Index make; /* an index that could tell, but is not in the file (k, xp NULL: none) */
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
/* cold_index.c: an index of t as it is in the file. */
typedef struct ColdIndex {
    Db *db;
    const Table *t;
    ColIdxFile f;
    uint64_t made;     /* the generation it describes */
    int col;           /* its first column (-1: values of its own) */
    bool missing;      /* (open failed:) the file does not have it */
    bool pairs;        /* its entries are in the order of both prefixes */
    const KeyPair *p;  /* what was asked for: n pairs, */
    int n;
    uint64_t *run;     /* … the entries [run[2i], run[2i+1]) of each, */
    uint64_t total;    /* … how many */
} ColdIndex;
bool cold_index_open(Db *db, const Table *t, const Index *ix, ColdIndex *c);
/* As many rows of t are worth looking up one by one. */
uint64_t cold_index_most(Db *db, const Table *t);
/* The entries for the pairs p; false: more than most (or damaged). */
bool cold_index_count(ColdIndex *c, Arena *a, const KeyPair *p, int n, uint64_t most, uint64_t *total);
/* Their rows (perhaps a few others), as rowids in a: need->ids. */
bool cold_index_ids(const ColdIndex *c, Arena *a, Need *need);
/* The first (back: last) k rows of the entries [from, to) in the order of
 * their first (second) item, with all that share the last one's prefix, and
 * every row changed since the index was stored. */
bool cold_index_first(const ColdIndex *c, Arena *a, uint64_t from, uint64_t to, bool second, uint64_t k, bool back, Need *need);
/* The rows of the one source that WHERE can be true for by the index that
 * finds the fewest; false: none can (need->make: one could). */
bool cold_by_index(Scan *sc, const Table *t, const Expr *where, Need *need);
/* The index ix of a stand-in for t, which is in memory now, is made there
 * (and stored after the statement). */
void cold_make_index(Db *db, Table *t, const Index *ix);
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
