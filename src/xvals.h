/* Indexes that a table's own columns cannot be looked up by: on expressions,
 * with a collation other than BINARY, or with a WHERE (partial).
 *
 * The values of such an index's items are kept in a table of their own, a
 * "value table": the same rows at the same positions with the same rowids,
 * its columns the items (texts as their collation compares them:
 * value_coll_key). A partial index has a column more in front: 1 for the
 * rows it holds, and all NULLs for the others. An ordinary column index
 * (colindex.h) on that table is then the index, and the positions it finds
 * are positions in the table itself.
 *
 * Value tables are made when a lookup wants them (a small table's at once,
 * others for the second lookup) and follow the table: rows changed in place
 * are noted, appended ones are seen by their number, deleted ones leave at
 * once; the next lookup computes what is missing. After any other change
 * they are made anew when wanted.
 *
 * Ownership: a Table owns its XVals list (xvals_free). XPaths live in the
 * statement arena (Db.xpaths). Threads: a reader changes a value table only
 * while no reader of the same table version can use it (XVals.ready), and
 * under a lock that table_clone takes, too. */
#ifndef MINIDB_XVALS_H
#define MINIDB_XVALS_H

#include "ast.h"
#include "catalog.h"

struct Db;

/* One of these indexes, bound to a row of the table alone, for a statement. */
typedef struct XPath {
    uint64_t seq;           /* its number (TableKey.seq, XIndex.seq) */
    const char *name;       /* NULL: a constraint's */
    const TableKey *key;    /* one of Table.keys, Table.indexes; or */
    const XIndex *x;        /* one of Table.xindexes */
    bool unique;
    int n;
    Expr **e;               /* the items */
    int *coll;
    bool *desc;             /* per item (NULL: none is; the value table's index ascends all the same) */
    Expr *where;            /* partial: the condition */
    TableKey over;          /* the key of the value table's index */
    int *reads, nreads;     /* the columns its items and WHERE read */
    TableKey plain;         /* a partial index of columns alone as a key of the table (else n is 0) */
} XPath;

/* The value table's column of item i. */
static inline int xpath_col(const XPath *p, int i) { return p->where ? i + 1 : i; }

/* t's indexes of these kinds, *n of them (kept for the statement); of a
 * stand-in (cold.h), too, whose value tables are never made. */
const XPath *xpaths_of(struct Db *db, Table *t, int *n);
/* Does an index of these kinds, one of CREATE INDEX, start with column c, or have it anywhere? */
bool xpath_has(struct Db *db, Table *t, int c, bool anywhere);
/* The value table of index seq, if it is there and up to date; *partial. */
const Table *xvals_ready(const Table *t, uint64_t seq, bool *partial);
/* The value table of p with all rows of t; NULL: not worth making it yet,
 * or an item cannot be computed for some row (the scan reports it if it
 * matters). */
Table *xvals_table(struct Db *db, Table *t, const XPath *p);
/* Has item i of p a number (XV_NUMBERS), a text (XV_TEXTS) in some row of
 * p's value table, which is there? (Comparisons that would convert them
 * cannot be looked up then.) */
enum { XV_NUMBERS = 1, XV_TEXTS = 2 };
bool xvals_have(const Table *t, const XPath *p, int i, int kinds);
/* Is e, an expression of a query, item (of an index, or its WHERE)? base:
 * the number of the table's first column in the query's rows. */
bool xpath_same(const Expr *e, const Expr *item, int base);

/* Rows of t were replaced in place, or deleted (as colidx_changed and
 * colidx_deleted, which call these); nothing but appended rows changed
 * since version v0; the lists of a new version of t; index seq is gone. */
void xvals_changed(Table *t, uint64_t v_start, const bool *cols, const size_t *pos, Row *const *fresh, size_t n);
void xvals_deleted(Table *t, uint64_t v_start, size_t old_len, const size_t *pos, size_t n);
void xvals_carry(Table *t, uint64_t v0);
void xvals_clone(Table *c, const Table *t);
void xvals_drop(Table *t, uint64_t seq);
void xvals_free(struct XVals *first);

#endif
