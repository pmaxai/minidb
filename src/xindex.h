/* Indexes on expressions or with a WHERE (partial indexes): Table.xindexes.
 * They are kept as their CREATE INDEX text and are no access path; a
 * UNIQUE one is enforced by INSERT and UPDATE (constraint.c through
 * XKeys). Ownership: everything made here lives in the statement arena. */
#ifndef MINIDB_XINDEX_H
#define MINIDB_XINDEX_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ast.h"
#include "catalog.h"
#include "eval.h"
#include "hashmap.h"
#include "strbuf.h"

struct Db;
struct SourceList;

/* A unique XIndex parsed and bound for one statement, with the keys of the
 * table's rows (made on first use) for finding clashes. */
typedef struct XKey {
    const XIndex *x;
    Expr **exprs;
    int n;
    Expr *where;       /* NULL: every row */
    int *colls;        /* per item: the collation equality uses */
    const int *cols;   /* per item: the column when all items are plain columns, else NULL */
    /* the statement's new rows: key bytes -> chain of their positions */
    bool built;
    HashMap map;
    VEC(size_t) pos;
    VEC(size_t) next;
    size_t nrows;
    StrBuf sb;
} XKey;

/* CREATE INDEX on expressions / with a WHERE: checks the expressions as
 * SQLite does (columns of t, no subqueries, aggregates, windows or
 * non-deterministic functions), that a UNIQUE one holds for the rows,
 * and adds it to t (already the writable table). */
bool xindex_create(struct Db *db, Table *t, const IndexDef *d, DbError *err);
/* The unique XIndexes of t, parsed and bound to sl (*n of them). */
bool xkeys_prepare(struct Db *db, Table *t, const struct SourceList *sl, XKey **out, int *n, DbError *err);
/* XIndex x parsed and bound to a row of t, everything in a (k: exprs, n,
 * colls and where; not for finding clashes). */
bool xindex_bind(Arena *a, Table *t, const XIndex *x, XKey *k, DbError *err);
/* The key bytes of a row in k (false: the row is not in the index: WHERE
 * not true, or a NULL part). */
bool xkey_bytes(EvalCtx *ctx, XKey *k, const Value *vals, int64_t rowid, StrBuf *out, bool *in, DbError *err);
/* A clash of new row (vals, rowid) in k: a table row not gone (*r: through
 * a lookup of the rows' keys kept on t), or an earlier new row added with
 * xkey_add and not skipped (*j). */
bool xkey_clash(EvalCtx *ctx, XKey *k, Table *t, const Value *vals, int64_t rowid, const bool *gone,
                const bool *skip, long *r, long *j, bool *found, DbError *err);
void xkey_add(EvalCtx *ctx, XKey *k, const Value *vals, int64_t rowid, size_t j);
/* An UPDATE replacing rows old[j] by fresh[j] (NULL: kept) in place, no
 * row deleted, rowids kept: the rows' keys kept on t for the n unique
 * XIndexes k (valid at version v) lose the old rows' keys before the old
 * rows go, and take the new rows' after (t at its new version). */
void xkeys_rows_out(EvalCtx *ctx, XKey *k, int n, Table *t, uint64_t v, Row *const *old, Row *const *fresh, size_t m);
void xkeys_rows_in(EvalCtx *ctx, XKey *k, int n, Table *t, uint64_t v, Row *const *fresh, size_t m);
void xkeys_free(XKey *k, int n);
/* The UNIQUE error of k for the new row vals. */
bool xkey_error(EvalCtx *ctx, const Table *t, const XKey *k, const Value *vals, uint32_t off, DbError *err);
/* x's items for PRAGMA index_info: the column (-2: an expression), the
 * collation, DESC (statement arena). */
bool xindex_items(struct Db *db, Table *t, const XIndex *x, int *n, int **cids, int **colls, bool **desc, DbError *err);
/* Whether XIndex x reads column name (for DROP COLUMN). */
bool xindex_reads(struct Db *db, const Table *t, const XIndex *x, const char *name);
/* x's text with column old renamed to new / its table renamed to new
 * (malloc'd), as SQLite rewrites the stored text. */
char *xindex_rename_column(const XIndex *x, const char *old, const char *new_name);
char *xindex_rename_table(const XIndex *x, const char *new_name);

#endif
