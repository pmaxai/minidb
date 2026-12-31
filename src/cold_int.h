/* Shared by the parts of cold.h: cold.c (stand-ins, which rows a one-table
 * scan needs), cold_join.c, cold_stream.c, cold_write.c. */
#ifndef MINIDB_COLD_INT_H
#define MINIDB_COLD_INT_H

#include "cold.h"
#include "colidx_file.h"
#include "ixpick_int.h"
#include "rowmem.h"

/* The first two columns of an index (-1: none) as its entries tell them:
 * their prefixes, whole values. */
typedef struct EntryCols {
    int col[2], aff[2];
    uint64_t *p[2];
} EntryCols;

/* The rows a query needs, as positions [from, from + n) in t's tree
 * or as rowids. */
typedef struct Need {
    uint64_t from, n;
    const int64_t *ids;
    int nids;
    int near;  /* … so many of them follow another one closely: likely in the same page (bt_get_each) */
    bool part; /* only the first ones in an order (cold_index_first) */
    uint64_t looked; /* rows read to find that out */
    bool ends; /* the first and the last row */
    const EntryCols *in; /* not NULL: these are all the columns read of the rows ids, and nothing changed since */
    const bool *want; /* the columns read, per column (NULL: all of them); others are NULL in the stand-in */
    Index make; /* an index that could tell, but is not in the file (k, xp NULL: none) */
} Need;

/* What finding one row costs, in rows read one after the other while the
 * whole table is read. */
uint64_t cold_descent(Db *db, const Table *t);
/* … so many of them, by ascending rowids: no more than all of t. */
uint64_t cold_ids_cost(Db *db, const Table *t, uint64_t n);
/* … and the needed ones of t. */
uint64_t cold_cost(Db *db, const Table *t, const Need *need);
/* Rows as they lie in the file into a stand-in (cold_fill_row as BtVisit,
 * with the Fill); in the end table_touch(to). */
typedef struct Fill {
    Table *to;
    Arena a;
    Value *vals;
    RowBulk bulk;
    const bool *want; /* Need.want */
} Fill;
void cold_fill_begin(Fill *f, Table *to);
bool cold_fill_row(void *ud, int64_t rowid, const uint8_t *data, uint32_t len);
void cold_fill_end(Fill *f);
/* Which columns the query of sc (ctx->sel) reads of its tables, side by side
 * (use[c] != 0), ncols in all. */
void cold_columns_used(const Scan *sc, uint8_t *use, int ncols);
/* Can the n prefixes of a column of affinity aff be read back (ints: it holds
 * no numbers but integers that prefixes tell)? */
bool cold_prefixes_readable(const uint64_t *p, size_t n, int aff, bool ints);
/* The needed rows of t into the stand-in to. */
bool cold_read(Db *db, const Table *t, Table *to, const Need *need);
/* Which rows of the one source's table t can matter, given WHERE (bound)
 * and the scan's limits; false: not known, or too many. *ok = false: the
 * file is damaged. */
bool cold_find_need(Scan *sc, const Table *t, const Expr *where, Need *need, bool *ok);
/* cold_join.c: the rows that a pass through source k's table finds for WHERE's terms on
 * it alone, if they are few. */
bool cold_scanned(Scan *sc, const Expr *where, int k, Need *need);
/* Sorts ids and leaves each once; returns how many. */
int cold_unique_ids(int64_t *ids, size_t n);
/* cold_index.c: an index of t as it is in the file. */
typedef struct ColdIndex {
    Db *db;
    const Table *t;
    ColIdxFile f;
    uint64_t made;     /* the generation it describes */
    const TableKey *k; /* (Index) */
    const XPath *xp;
    int col;           /* its first column (-1: values of its own) */
    bool missing;      /* (open failed:) the file does not have it */
    bool pairs;        /* equal first prefixes are equal values, the second ones in order behind them */
    bool exactly;      /* (set before cold_index_count:) runs are wanted without a row too many */
    const KeyPair *p;  /* what was asked for: n pairs, */
    int n;
    uint64_t *run;     /* … the entries [run[2i], run[2i+1]) of each, */
    uint64_t total;    /* … how many */
    bool exact;        /* the last run is exactly that (but for rows changed since), */
    bool one;          /* … its first items all have the same value */
    bool tied;         /* (set before cold_index_first:) of rows with one value the first ones by rowid do */
    uint64_t looked;   /* rows read */
} ColdIndex;

/* cold_edge.c: rows of an index's entries, compared with values. */
typedef struct ColdLook {
    ColdIndex *c;
    Arena a;
    EvalCtx ctx;
    DbError err;
    Value *vals;       /* the columns that the first two items read (reads, all below upto) */
    bool *reads;
    int upto;
    const Value *v[2]; /* items from … n - 1 are compared with these, */
    int from, n;
    int cmp;           /* … the row's are smaller (-1), equal, greater */
    bool found;        /* the row is there, as it was when the index was stored */
    Value *keep;       /* not NULL: item `from` goes there, in the arena */
    Arena *keep_in;
    uint64_t looked;
    uint64_t last, behind; /* cold_entries: the last pair's largest prefix, and how many entries are not above it (0: none yet) */
} ColdLook;
void cold_look_begin(ColdLook *l, ColdIndex *c);
/* Item i of the index for a row's bytes (a text stays until the next look). */
bool cold_look_item(ColdLook *l, int i, int64_t rowid, const uint8_t *data, uint32_t len, Value *v);
void cold_look_end(ColdLook *l);
bool cold_look(ColdLook *l, int64_t rowid);
/* The entries [*from, *to) for p, and a few too many (c->exact, c->one). */
bool cold_entries(ColdLook *l, const KeyPair *p, uint64_t *from, uint64_t *to);

bool cold_index_open(Db *db, const Table *t, const Index *ix, ColdIndex *c);
/* As many rows of t are worth looking up one by one. */
uint64_t cold_index_most(Db *db, const Table *t);
/* Its data does not count any more (it was opened: too much has changed). */
bool cold_index_old(const ColdIndex *c);
/* The entries for the pairs p; false: more than most (or damaged: total 0). */
bool cold_index_count(ColdIndex *c, Arena *a, const KeyPair *p, int n, uint64_t most, uint64_t *total);
/* Their rows (perhaps a few others), as rowids in a: need->ids. */
bool cold_index_ids(const ColdIndex *c, Arena *a, Need *need);
/* The same with need->in: these entries have all that the query reads of its
 * source k, whose table t is: as many as they are, no row is looked up. (Not
 * once a row changed since the index was stored.) */
bool cold_from_entries(Scan *sc, int k, const Table *t, const ColdIndex *c, Need *need);
/* The first (back: last) k rows of the entries [from, to), which are in the
 * order of item i (a column, 0 or 1; -1: of their rowids), with all that have the last one's value
 * there, and every row changed since the index was stored that does not lie behind that one (and
 * that c->p may ask for). need->part: there may be more. */
bool cold_index_first(ColdIndex *c, Arena *a, uint64_t from, uint64_t to, int i, uint64_t k, bool back, Need *need);
/* The rows of the one source that WHERE can be true for by the index that
 * finds the fewest; false: none can (need->make: one could). */
bool cold_by_index(Scan *sc, const Table *t, const Expr *where, Need *need);
/* Without a WHERE: the first rows in the order the scan asks for. */
bool cold_by_order(Scan *sc, const Table *t, Need *need);
/* The first rows in rowid order (Scan.order_rowid) that pass where, among
 * those at the positions [from, from + n). */
bool cold_first_rows(Scan *sc, const Table *t, const Expr *where, uint64_t from, uint64_t n, Need *need);
/* The index ix of a stand-in for t, which is in memory now, is made there
 * (and stored after the statement). */
void cold_make_index(Db *db, Table *t, const Index *ix);
/* All of t has been read since its stand-in was made, by a subquery, say: the
 * stand-in must give way (what a transaction changed is in t alone then). */
bool cold_over(const Table *t);
/* Source k is read whole after all, and takes the place of its stand-in;
 * false with the error set when the file cannot be read. */
bool cold_give_way(Scan *sc, int k);
/* Sets the error of a damaged file; returns false. */
bool cold_unreadable(Scan *sc);

/* cold_join.c: fills the stand-ins among several sources. */
bool cold_fill_join(Scan *sc, const Expr *where);

/* cold_stream.c: rows from … from + n − 1 of t pass through to. */
bool cold_stream_start(Scan *sc, Table *t, Table *to, uint64_t from, uint64_t n);
/* The other threads that read ahead for it stop; no further rows come. */
void cold_stream_rest(Table *to);
void cold_stream_end(Table *to);

#endif
