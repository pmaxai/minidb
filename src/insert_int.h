/* INSERT's rows on their way into the table: shared by dml_insert.c and
 * upsert_bulk.c. */
#ifndef MINIDB_INSERT_INT_H
#define MINIDB_INSERT_INT_H

#include "dml.h"

/* Rows to insert, built completely before any is stored, so a failing
 * row stores nothing. */
typedef struct InsertBuf {
    Arena *a;
    Table *t;
    const Insert *ins;
    const int *target; /* value i goes to column target[i] */
    const bool *again; /* value i's column was named before: it is not used (NULL: none was) */
    int ntarget;
    uint32_t off;      /* error position */
    VEC(Value *) rows;
    bool as_given;     /* excluded.* may show the values without the columns' types: they are kept, */
    VEC(Value *) given; /* per row and target (insert_excluded) */
    bool filled;       /* the rows are complete (insert_fill) */
    long long stored;  /* rows insert_upsert stored as new ones (not updates) */
    struct ByRow *by;  /* rows one by one: what DO UPDATE's subqueries keep (byrow.h); NULL: it has none */
} InsertBuf;

/* Defaults and generated columns of every row of b. */
bool insert_fill(InsertBuf *b, Cons *cs, DbError *err);
/* insert_fill, the constraint checks; stores the rows only if all pass. */
bool insert_store(Db *db, InsertBuf *b, Output *out, DbError *err);
/* … of an INSERT with ON CONFLICT clauses. */
bool insert_upsert(Db *db, InsertBuf *b, Output *out, DbError *err);
/* The stand-in for the cold table called name with the rows that b's new
 * ones may meet; NULL: read the table. */
Table *upsert_stand_in(Db *db, const InsertBuf *b, const char *name, bool *ok, DbError *err);
/* The rowid that new row full (raw as given) names, if any. */
bool insert_rowid(const InsertBuf *b, const Value *raw, const Value *full, int64_t *rowid);
/* What excluded.* is for new row r (its values: full; own: the rowid it has
 * or would get), which met the row with rowid hit. */
Value *insert_excluded(const InsertBuf *b, const Upsert *u, size_t r, Value *full, int64_t own, bool rowid_known,
                       int64_t hit);
/* An upsert's rows all at once: what becomes of each is worked out first,
 * then the new rows are stored together and the changed ones replaced
 * together. False: nothing was changed, they have to go one by one (a
 * table or clause it is not for, or an error: found again in its order).
 * True with err set: something is wrong in here. */
bool upsert_bulk(Db *db, InsertBuf *b, long long *changes, DbError *err);

#endif
