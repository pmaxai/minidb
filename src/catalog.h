/* Catalog and in-memory tables (until the page store of stage 6).
 *
 * Ownership: the Catalog owns its Tables (catalog_free / catalog_drop free
 * them). A Table owns its column names and its rows; each row is one
 * block (rowmem.h) holding the Value array and all payload bytes. Constraint
 * texts and key column arrays are owned by the Table too. */
#ifndef MINIDB_CATALOG_H
#define MINIDB_CATALOG_H

#include <stdbool.h>
#include <stdlib.h>

#include "hashmap.h"
#include "rownotes.h"
#include "util.h"
#include "value.h"

typedef enum {
    AFF_NONE = 0,   /* BLOB / no type */
    AFF_TEXT,
    AFF_NUMERIC,
    AFF_INTEGER,
    AFF_REAL,
} Affinity;

typedef struct Column {
    char *name;
    char *decl_type;   /* as written, may be "" */
    Affinity aff;
    bool no_aff;       /* temp table column from an expression: no affinity in
                          comparisons (SQLite's "none", unlike a BLOB column) */
    bool kept;         /* … of a subquery or view: SQLite has it there even if nothing reads it */
    bool worked;           /* … of one that SQLite folds into the query that reads it (Table.folds): worked out there, no column of a table */
    int vec_dims;      /* > 0 for VECTOR(n) columns */
    bool not_null;
    unsigned char nn_conflict; /* NOT NULL ON CONFLICT … (OnConflict; OC_NONE: none) */
    char *default_sql; /* DEFAULT expression text (re-parsed per statement), NULL = none */
    Value *fill;       /* ADD COLUMN … DEFAULT: what rows have in it that were stored before and end before it (docs/STORAGE.md; NULL: NULL) */
    char *gen_sql;     /* generated column: expression text, NULL = an ordinary column */
    char *gen_model;   /* generated column calling embed(): the model's name and */
    char *gen_fp;      /* weights fingerprint when the column was made (else NULL) */
    int coll;          /* COLLATE of the column (Collation) */
    bool gen_stored;   /* gen_sql: written STORED (table_xinfo: hidden 3, else 2; both are stored here) */
    char strict;       /* STRICT table: 'i' INT/INTEGER, 'r' REAL, 't' TEXT, 'b' BLOB, 'a' ANY; 0 not strict */
    /* (from here on: what readers note, atomic) */
    uint64_t searched; /* vectors read one by one from the rows for searches (vecnear.c vec_searched) */
    uint64_t alike;    /* what a sample said of its equal values (joinown.c own_per_key; 0: not asked yet), */
    uint64_t found;    /* … and what its index did */
} Column;

/* PRIMARY KEY / UNIQUE: no two rows with equal, non-NULL values in all of
 * cols. (An INTEGER PRIMARY KEY is the rowid instead: Table.ipk.) */
typedef struct TableKey {
    int *cols;
    int *colls;        /* per column: an explicit COLLATE (Collation) or -1; NULL: none (the columns' own) */
    bool *desc;        /* per column: written DESC (index_xinfo, the schema text; lookups ignore it); NULL: none */
    int n;
    bool primary;
    unsigned char conflict; /* ON CONFLICT … of the constraint (OnConflict; OC_NONE: none) */
    char *name;        /* CREATE [UNIQUE] INDEX name; NULL for constraints */
    char *sql;         /* … its text as written (table_text.h); NULL: not known */
    uint64_t seq;      /* creation order among tables and indexes (catalog_next_seq) */
    /* An index on expressions, for a plan (joinitems.c; its numbers of columns go on behind the rowid's): */
    const struct XPath *path;
    const struct Table *values; /* … the table of its items' values, row for row, */
    const struct TableKey *over; /* … and the key of that */
} TableKey;
/* CREATE [UNIQUE] INDEX with an expression or a WHERE (partial index):
 * kept as its statement text (parsed again where it is needed); looked up
 * through a table of its values (xvals.h). A unique one is enforced
 * (constraint.c). */
typedef struct XIndex {
    char *name;
    char *sql;         /* the CREATE INDEX text as written (SQLite keeps it so) */
    bool unique;
    bool partial;      /* has a WHERE */
    uint64_t seq;      /* creation order among tables and indexes */
} XIndex;

/* CREATE TRIGGER (trigger.h). */
typedef struct Trigger {
    char *name;
    char *sql;         /* its text as SQLite keeps it (parsed again by who runs it) */
    char *on;          /* a TEMP one on a stored table: that table (temp.h); else NULL: the table it is kept by */
    int event;         /* StmtKind: ST_INSERT, ST_UPDATE, ST_DELETE */
    uint64_t seq;      /* creation order among tables, indexes and triggers */
} Trigger;
void trigger_clear(Trigger *t);

/* FOREIGN KEY … REFERENCES … (fkey.h). */
typedef struct ForeignKey {
    int *cols;         /* the table's own columns */
    int n;
    char *parent;      /* the table meant (it need not exist) */
    char **to;         /* its columns; NULL: its PRIMARY KEY */
    unsigned char on_delete, on_update; /* FkAction */
    bool deferred;     /* checked at COMMIT */
    bool of_column;    /* written at its column (the schema text) */
} ForeignKey;
void fkey_clear(ForeignKey *f);

/* The collation key column j compares under (declared in the key, else
 * the column's). */
#define key_coll(t, k, j) ((k)->colls && (k)->colls[j] >= 0 ? (k)->colls[j] : (k)->cols[j] >= 0 ? (t)->cols[(k)->cols[j]].coll : 0)


/* Tables of fewer rows are read at once when they are needed, and get no
 * stored index. (Tests of what is done for larger ones build with a small
 * number: tools/small_limits.sh.) */
#ifndef LARGE_TABLE_ROWS
#define LARGE_TABLE_ROWS 4097
#endif

/* Rows are immutable once built. A transaction's table copy shares rows
 * with the table as of BEGIN, so rows are reference counted. */
typedef struct Row {
    int64_t rowid;
    uint32_t refs;     /* (row_ref, row_unref) */
    uint32_t chunked;  /* lies in a chunk (rowmem.h) */
    Value vals[];      /* ncols values; payload bytes follow */
} Row;

/* Row positions of a table sorted by one column (value_compare, then
 * rowid): the access path of CREATE INDEX / UNIQUE columns. A cache
 * built from the rows (colindex.c); valid while Table.version and the row
 * count are what it was built at. */
typedef struct ColIndex {
    struct ColIndex *next;
    int col;
    int *key, nkey;          /* sorted by these columns (the index's), then rowid */
    uint64_t version;        /* Table.version when built (set last; UINT64_MAX: never) */
    size_t nrows;
    uint32_t *pos;           /* nrows positions into Table.rows; NULL = not built */
    uint32_t *refs;          /* how many ColIndex nodes (clones of the table) share pos and pfx */
    uint64_t *pfx;           /* per position: an order-keeping 8-byte prefix of the
                                first key column (colindex.c key_prefix) */
    bool ints;               /* every number in the first key column is an integer the prefix
                                holds in full: equal prefixes are equal numbers (colindex.c) */
    uint64_t wanted_at;      /* a lookup wanted it at this version (0: none did) */
    int wants;               /* how many did since it was built last */
    bool built;              /* it was once (its clones: or theirs) */
    size_t cap;              /* entries pos and pfx have room for */
    uint64_t used;           /* the last statement that got a pointer into pos (colidx_statement) */
    /* notes of changes since (colindex_int.h), rows as numbered in pos, ascending: */
    uint32_t *gone;          /* rows deleted */
    size_t ngone;
    uint32_t *redo;          /* rows whose key columns changed */
    size_t nredo;
    size_t looked;           /* rows looked at besides the arrays because of them */
} ColIndex;

/* A unique key's rows by key value, for single-row uniqueness checks
 * and upsert targets (constraint.c key_index): covers rows [0, nrows)
 * while version is the table's; table_insert_rowid keeps it valid across
 * appended rows, which the next lookup indexes. Owned by the Table. */
typedef struct KeySlot {
    uint64_t h;       /* keyidx.h key_hash */
    Row *row;         /* NULL: an empty slot */
} KeySlot;
typedef struct KeyIdx {
    KeySlot *slot;    /* the rows by the hash of their key (NULL-free keys only), open addressing */
    size_t cap, n;    /* slots (a power of two; 0: none yet), rows in them */
    HashMap map;      /* of a unique XIndex instead: key bytes → Row* (xindex.c) */
    uint64_t version; /* Table.version it is valid at */
    uint64_t seq;     /* TableKey.seq of its key */
    size_t nrows;     /* rows indexed */
    bool same;        /* of a column that is no key: it has equal values (keyidx.h key_found) */
} KeyIdx;

typedef struct TableCheck {
    char *sql;         /* the CHECK's expression */
    int col;           /* the column it was written at (it is dropped with that), */
} TableCheck;
enum { CHECK_OF_TABLE = -1, CHECK_ANYWHERE = -2 }; /* … none, not known (files written before 2026-12-23) */

typedef struct Table {
    char *name;
    int ncols;
    Column *cols;
    int refs;           /* holders of this object (table_free lets go of one) */
    VEC(Row *) rows;    /* read directly; changed as rows.h says */
    size_t rows_gap;    /* free places before rows.items (rows deleted there) */
    struct RowBuf *rb;
    struct CacheSet *caches; /* copies and indexes made from the rows, shared by
                                the versions of the table (cacheset.h) */
    uint64_t version;   /* bumped by every change of rows (table_touch) */
    uint64_t birth;     /* no other Table, of any time, has the same */
    /* since version grow_from rows were only appended (table_touch_grown):
     * what a cache read at a version from there on is right for the
     * positions it had (table_grown_since); grow_at, grow_len: the version
     * and row count after the last such touch */
    uint64_t grow_from, grow_at;
    size_t grow_len;
    struct RowNotes *notes; /* the rows changed lately (owned; rownotes.h), NULL: not known */
    uint64_t seq;       /* creation order (minidb_schema, --describe): new at
                           table_new, kept by table_clone; files keep the
                           order (catalog record written by seq) */
    ColIndex *colidx;   /* cached column indexes (owned; colindex.c) */
    struct XVals *xvals; /* values of indexes on expressions, collated and partial ones (owned; xvals.c) */
    KeyIdx *keyidx;     /* cached unique-key lookups (owned; constraint.c) */
    int nkeyidx;
    /* key lookup thrift (constraint.c): lookups served since the last
     * build, and rebuilds declined since (a build costs ~30 scans) */
    uint32_t ki_hits, ki_declined;
    bool ki_built;
    bool ord;             /* cached: rows are in rowid order (at ord_version) */
    uint64_t ord_version;
    int64_t last_rowid; /* largest rowid in use, 0 when empty (next = +1) */
    int ipk;            /* INTEGER PRIMARY KEY column (= rowid), -1 if none */
    unsigned char ipk_conflict; /* … ON CONFLICT … (OnConflict) */
    bool conflicts;     /* a constraint has an ON CONFLICT action of its own */
    VEC(TableKey) keys;    /* enforced: PRIMARY KEY, UNIQUE, unique indexes */
    VEC(TableKey) indexes; /* plain CREATE INDEX (not enforced, unused yet) */
    VEC(XIndex) xindexes;  /* indexes on expressions or with a WHERE (owned) */
    VEC(Trigger) triggers; /* in creation order (owned) */
    VEC(ForeignKey) fkeys; /* as written (owned) */
    char *sql;             /* CREATE TABLE's text as written, ALTERs worked in (table_text.h); NULL: not known */
    bool norowid;          /* CREATE TABLE … WITHOUT ROWID: rowids are labels in key order (labels.h) */
    bool strict;           /* CREATE TABLE … STRICT (Column.strict) */
    bool temp;             /* CREATE TEMP TABLE: this process's own, never written to the file
                            * (kept when the catalog is read again), not in minidb_schema */
    bool autoinc;          /* INTEGER PRIMARY KEY AUTOINCREMENT: last_rowid never goes back (the
                            * largest rowid ever used: rowids are not used again; sqlite_sequence) */
    /* automatic single-column indexes that joins added (access.c), as
     * SQLite's transient automatic indexes: never stored, listed or
     * cloned; dropped when columns change */
    VEC(TableKey) auto_keys;
    TableCheck *checks;
    int nchecks;
    int txn_level;      /* created or copied at this savepoint level of the open
                           transaction (1 = BEGIN's), 0 = before it (txn.c) */
    /* in a database file (store.c): the table's identity there (never
     * reused; 0 = not committed yet), the row tree this version was read
     * from (page 0 = empty), the generation that wrote its root page, and
     * the rows in it */
    uint64_t uid;
    uint32_t root;
    uint64_t root_gen, root_rows;
    uint64_t mem_gen;   /* rows are the tree's as of this generation (stale when < root_gen) */
    bool cold;          /* rows not read from the file yet (store_ready reads them) */
    int preparing;      /* server: sessions that read them, and make its search indexes, right
                         * now (atomic); others go on with the file until then */
    struct ColdStream *stream; /* a stand-in whose rows pass through in blocks (cold.c) */
    bool partial;       /* … for a write (cold_write.h): rows are missing, the others matter */
    /* a file mapped for the rows' vectors, which point into it instead of
     * having copies (read_vectors): unmapped when the table goes */
    void *mapped;
    size_t mapped_len;
    bool last_unsure;   /* … and last_rowid is to be found again */
    bool part;          /* … kept by a transaction from one statement to the next (cold_write.h): cold, but
                         * with the rows changed so far (and others); store_ready adds the rest */
    uint64_t part_work; /* … its cold_work */
    struct Table *origin; /* this is a stand-in for a cold table, with only the rows a statement
                           needs (cold.h); */
    bool matched;       /* … with a MATCH on it, */
    bool replaced;      /* … that uses origin itself after all */
    uint64_t cold_work; /* rows read from the tree for single statements since (cold_charge); of a stand-in: it is filled */
    uint64_t descent;   /* (atomic) its root << 32 | bt_descent there (cold_descent) */
    uint64_t def_hash;  /* of its definition's bytes in the catalog record */
    /* The changes since the file's tree: rowids inserted, replaced or
     * deleted, numbered from log_from on over all versions of the table
     * (a version continues the numbering of the one it was made from).
     * tree says up to which number they are in the file. Changes below
     * log_all are not listed: the whole tree is written anew. */
    struct TableTree *tree;
    VEC(int64_t) log;
    uint64_t log_from, log_all;
    size_t log_look; /* a log this long is looked at again: whether it is still better than log_all */
    bool unsorted;      /* rows may be out of rowid order (table_mark_unsorted) */
    size_t sorted_len;  /* … only from this position on */
    bool unsteady;      /* a view's rows: they differ from run to run (random()) */
    bool folds;         /* the rows of a subquery, view or WITH table that SQLite folds into the query (jc_folded) */
    short expected;     /* … 1000 + 10 * log2 of the rows SQLite expects in it (Select.expected; 0: not known) */
    uint32_t made_for, made_in; /* a WITH table's: 1 + where the FROM item is that it was made for (Source.again); … the query around that item's (0: none) */
    bool auto_index;    /* statement temp table (CTE / FROM subquery result): joins may add
                           plain indexes on their own (access.c), lookups from 16 rows */
    bool of_step;       /* the rows that a step of WITH RECURSIVE reads: SQLite makes no automatic index on them */
    struct FtsTable *fts; /* fts5 virtual table (owned, fts.h), NULL = ordinary */
    char *view_sql;     /* a view (view.c): its CREATE VIEW text (owned); no rows; columns
                           = the names given in CREATE VIEW v(a, b), else none */
    /* a WITH RECURSIVE result whose rows come as a scan asks for them
     * (cte.c cte_gen_more); owned, freed with the table */
    struct CteGen *gen;
    struct CteGen *again; /* … how a recursion whose rows are all here makes them again (cte_again) */
} Table;

/* The table's row tree as of the last commit this process made or read,
 * shared by the versions of the table (table_tree_lock guards it, and the
 * tree fields and log of a version while another thread copies it). */
typedef struct TableTree {
    int refs;
    uint32_t root;
    uint64_t gen, rows;
    uint64_t flushed; /* changes numbered below this are in it */
} TableTree;
void table_tree_lock(void);
void table_tree_unlock(void);
/* t gets its identity in the file: all of it is still to be written. */
void table_set_uid(Table *t, uint64_t uid);
/* Has t changes that are not in the file? */
bool table_changed(const Table *t);

struct CteGen;
void cte_gen_free(struct CteGen *g);

typedef struct Catalog {
    HashMap tables;    /* name (case-insensitive) → Table* */
} Catalog;

void catalog_init(Catalog *c);
void catalog_free(Catalog *c);
Table *catalog_find(Catalog *c, const char *name);
Table *catalog_create(Catalog *c, const char *name);
void catalog_drop(Catalog *c, const char *name);
/* Removes the table from the catalog without freeing it. */
void catalog_detach(Catalog *c, const char *name);
/* Adds t (or replaces the table of that name, which is not freed). */
void catalog_put(Catalog *c, Table *t);

/* A table outside the catalog (e.g. a table function result). */
/* The next number of the creation order shared by tables and indexes
 * (statements run on one thread; only compared, rebuilt at load). */
uint64_t catalog_next_seq(void);
/* Later numbers will be larger than seq (read from a file). */
void catalog_seen_seq(uint64_t seq);
/* How many rows it has; a stand-in's (cold.h): those of its table. */
static inline size_t table_rows(const Table *t) { return t->origin ? (size_t)t->origin->root_rows : t->rows.len; }
Table *table_new(const char *name);
/* Lets go of a reference; the last one frees the table. */
void table_free(Table *t);
static inline Table *table_ref(Table *t) {
    __atomic_add_fetch(&t->refs, 1, __ATOMIC_RELAXED);
    return t;
}
/* A malloc'd copy of a key's collations (NULL for NULL). */
int *key_colls_dup(const int *colls, int n);
/* A malloc'ed copy of n DESC flags, NULL when none is set. */
bool *key_desc_dup(const bool *desc, int n);
void table_key_free(TableKey *k);
int table_find_column(const Table *t, const char *name);
/* A Column.fill (NULL for one that needs none), one block to free. */
Value *column_fill(Value v);
void table_add_column(Table *t, const char *name, const char *decl_type);
/* A new row block holding copies of vals, refs = 1 (release: row_unref). */
Row *row_new(const Table *t, const Value *vals, int64_t rowid);
struct RowBulk;
/* The same for many rows at once (rowmem.h). */
Row *row_new_bulk(struct RowBulk *b, const Table *t, const Value *vals, int64_t rowid);
void row_free(Row *r);
/* With several threads (the server) the counts are atomic. */
extern bool rows_threaded;
static inline void row_ref(Row *r) {
    if (rows_threaded) __atomic_add_fetch(&r->refs, 1, __ATOMIC_RELAXED);
    else r->refs++;
}
static inline void row_unref(Row *r) {
    if (rows_threaded) {
        if (__atomic_sub_fetch(&r->refs, 1, __ATOMIC_ACQ_REL) == 0) row_free(r);
    } else if (--r->refs == 0) {
        row_free(r);
    }
}
/* Comparison affinity of column c: its Affinity, or -1 for none. */
static inline int col_cmp_aff(const Table *t, int c) {
    return t->cols[c].no_aff ? -1 : (int)t->cols[c].aff;
}
/* Every change of t->rows (added, removed, replaced or reordered rows, or
 * changed columns) must call this: it invalidates the column indexes. */
/* Area `first_use`, method `ahead` (the default; MINIDB_FIRST_USE=lazy:
 * not): what a table's first statements would make is made before them
 * (the order of appended rows here, column copies in colcache.h). */
bool first_use_ahead(void);
static inline void table_touch(Table *t) {
    t->version++;
}
/* The same, for changes that leave the rows in rowid order if they were. */
static inline void table_touch_ordered(Table *t) {
    if (t->ord_version == t->version) t->ord_version++;
    t->version++;
}
/* The same after rows were replaced or deleted that were all noted
 * (notes_row): what is made from the rows finds them quickly. */
static inline void table_touch_noted(Table *t) {
    const uint64_t was = t->version;
    table_touch_ordered(t);
    if (t->notes) notes_follow(t, was, 0, true);
}
/* The same after `added` rows were appended (0: none changed yet, the
 * writer touches again after its changes): the rows before them stay at
 * their positions, which caches use (table_grown_since). Any other touch
 * since the last of these, or rows taken away or put without one, starts
 * the span anew. */
static inline void table_touch_grown(Table *t, size_t added) {
    const bool kept = t->grow_at == t->version && t->rows.len == t->grow_len + added;
    const uint64_t was = t->version;
    table_touch_ordered(t);
    if (t->notes) notes_follow(t, was, added, false);
    if (!kept) t->grow_from = t->version;
    t->grow_at = t->version;
    t->grow_len = t->rows.len;
}
/* Whether t's rows at version v (of this Table object) are still its first
 * rows now, at the same positions: only appends since. */
static inline bool table_grown_since(const Table *t, uint64_t v) {
    return t->grow_at == t->version && t->grow_len == t->rows.len && v >= t->grow_from && v <= t->version;
}
/* Rows out of rowid order (a smaller explicit rowid, OR REPLACE, UPDATE of
 * the rowid): a SQLite table scan returns rowid order, so the statement's
 * end sorts them (table_sort_rows) before anything reads the table again. */
void table_mark_unsorted(Table *t, size_t sorted); /* sorted: the first rows that are not */
/* Whether a table was marked since the last call (resets it). */
bool table_sort_pending(void);
/* Sorts t's rows by rowid if marked (and touches it). */
void table_sort_rows(Table *t);
/* Notes for the next commit that the row with this rowid was inserted,
 * replaced or deleted (nothing for tables without a place in a file: they
 * are written whole). Every change of a stored row must be noted. */
void table_log_(Table *t, int64_t rowid, bool added); /* (added: the row was put into the table just now) */
static inline void table_log(Table *t, int64_t rowid) {
    if (t->uid) table_log_(t, rowid, false);
}
/* All rows changed. */
void table_log_all(Table *t);
/* A new version of t: the schema copied, the rows (rows.h) and what was
 * made from them (cacheset.h) shared. */
Table *table_clone(Table *t);
/* The same without rows: they are still to be read from the file. (Also
 * while another thread reads t's.) */
Table *table_shell(Table *t);
/* Copies vals (already converted) into a new row. */
void table_insert(Table *t, const Value *vals);
/* Same with a given rowid (unique: checked by the caller). */
void table_insert_rowid(Table *t, const Value *vals, int64_t rowid);
/* The same with the row in b's chunks (rowmem.h; NULL: a block of its own). */
void table_insert_bulk(struct RowBulk *b, Table *t, const Value *vals, int64_t rowid);
/* Are t's rows not read yet? In the server another session may be reading
 * them right now, so the flag is only read like this. */
static inline bool table_cold(const Table *t) { return __atomic_load_n(&t->cold, __ATOMIC_ACQUIRE); }
/* The largest rowid, which the next one is above; 0 if there are no rows
 * (a stand-in for a table in the file may hold none of them). */
int64_t table_top_rowid(const Table *t);
/* last_rowid recomputed from the rows (after deletes or rowid changes). */
void table_reset_last_rowid(Table *t);

Affinity affinity_of_type(const char *decl_type);
/* Converts v as storing it in a column of affinity aff would. */
Value apply_affinity(Arena *a, Value v, Affinity aff);
/* STRICT: the columns' types (Column.strict; ANY keeps values as they
 * are); false with the error for a type STRICT does not know. */
struct DbError;
bool table_set_strict(Table *t, struct DbError *err);
/* CAST(v AS type) where the type has affinity aff (BLOB type = AFF_NONE). */
Value value_cast(Arena *a, Value v, Affinity aff);

#endif
