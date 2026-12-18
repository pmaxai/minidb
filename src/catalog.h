/* Catalog and in-memory tables (until the page store of stage 6).
 *
 * Ownership: the Catalog owns its Tables (catalog_free / catalog_drop free
 * them). A Table owns its column names and its rows; each row is one
 * malloc'd block holding the Value array and all payload bytes. Constraint
 * texts and key column arrays are owned by the Table too. */
#ifndef MINIDB_CATALOG_H
#define MINIDB_CATALOG_H

#include <stdbool.h>

#include "hashmap.h"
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
    int vec_dims;      /* > 0 for VECTOR(n) columns */
    bool not_null;
    char *default_sql; /* DEFAULT expression text (re-parsed per statement), NULL = none */
} Column;

/* PRIMARY KEY / UNIQUE: no two rows with equal, non-NULL values in all of
 * cols. (An INTEGER PRIMARY KEY is the rowid instead: Table.ipk.) */
typedef struct TableKey {
    int *cols;
    int n;
    bool primary;
    char *name;        /* CREATE [UNIQUE] INDEX name; NULL for constraints */
} TableKey;

typedef struct Row {
    int64_t rowid;
    Value vals[];      /* ncols values; payload bytes follow */
} Row;

typedef struct Table {
    char *name;
    int ncols;
    Column *cols;
    VEC(Row *) rows;
    int64_t last_rowid; /* largest rowid in use (next = +1) */
    int ipk;            /* INTEGER PRIMARY KEY column (= rowid), -1 if none */
    VEC(TableKey) keys;    /* enforced: PRIMARY KEY, UNIQUE, unique indexes */
    VEC(TableKey) indexes; /* plain CREATE INDEX (not enforced, unused yet) */
    char **checks;      /* CHECK expression texts */
    int nchecks;
} Table;

typedef struct Catalog {
    HashMap tables;    /* name (case-insensitive) → Table* */
} Catalog;

void catalog_init(Catalog *c);
void catalog_free(Catalog *c);
Table *catalog_find(Catalog *c, const char *name);
Table *catalog_create(Catalog *c, const char *name);
void catalog_drop(Catalog *c, const char *name);

/* A table outside the catalog (e.g. a table function result). */
Table *table_new(const char *name);
void table_free(Table *t);
void table_key_free(TableKey *k);
int table_find_column(const Table *t, const char *name);
void table_add_column(Table *t, const char *name, const char *decl_type);
/* A new row block holding copies of vals (caller owns it; free()). */
Row *row_new(const Table *t, const Value *vals, int64_t rowid);
/* Copies vals (already converted) into a new row. */
void table_insert(Table *t, const Value *vals);
/* Same with a given rowid (unique: checked by the caller). */
void table_insert_rowid(Table *t, const Value *vals, int64_t rowid);

Affinity affinity_of_type(const char *decl_type);
/* Converts v as storing it in a column of affinity aff would. */
Value apply_affinity(Arena *a, Value v, Affinity aff);
/* CAST(v AS type) where the type has affinity aff (BLOB type = AFF_NONE). */
Value value_cast(Arena *a, Value v, Affinity aff);

#endif
