/* What the files of foreign keys share (fkey.h explains the whole): fkey.c
 * has the plans, notes and checks, fkey_find.c finds rows, fkey_act.c does
 * what ON DELETE and ON UPDATE say, fkey_def.c keeps the definitions. */
#ifndef MINIDB_FKEY_INT_H
#define MINIDB_FKEY_INT_H

#include "fkey.h"

/* A key to be looked at. */
typedef struct FkKey {
    char *child;
    int fk; /* number in its table's fkeys */
    int n;
    Value vals[]; /* (their bytes behind them) */
} FkKey;

/* Parents' rows that changed or went (old, now), and the foreign key that
 * wants something done then. */
typedef struct FkMoves {
    char *parent, *child;
    int fk;
    bool update;
    VEC(Row *) old, now; /* (now: of an UPDATE) */
} FkMoves;

/* The foreign keys that mean one table, kept between rows. */
typedef struct FkRef {
    const Table *child;
    int fk;
    int *cols; /* the parent's key columns; NULL: it has no such key */
    bool plain;    /* its columns compare as the child's do: = finds all rows, */
    size_t moves;  /* 1 + its place in FkState.moves; 0: none yet */
} FkRef;

struct FkState {
    bool on, defer;
    int noting;      /* statements with fk_open (inside each other) */
    bool alone;      /* the outermost is a transaction of its own */
    bool dropping;   /* DROP TABLE: definitions that do not fit do not matter */
    VEC(FkMoves) moves;
    HashMap now, later; /* encoded key → FkKey: for the statement's end, for COMMIT */
    HashMap soon;    /* … for later if the statement does not fail */
    const Table *of; /* refs mean this table (until a statement changes the catalog) */
    VEC(FkRef) refs;
    DbError bad;     /* found while rows changed */
    Value *key;      /* room for one */
    int nkey;
};

static inline const ForeignKey *ref_key(const FkRef *r) { return &r->child->fkeys.items[r->fk]; }
static inline Value fk_value_at(const Table *t, const Value *vals, int64_t rowid, int col) {
    return col == t->ipk || col >= t->ncols ? v_int(rowid) : vals[col];
}
/* The key of a row in v; false if a value of it is NULL. */
static inline bool fk_key_from(const Table *t, const Value *vals, int64_t rowid, const int *cols, int n, Value *v) {
    for (int k = 0; k < n; k++) {
        v[k] = fk_value_at(t, vals, rowid, cols[k]);
        if (v[k].type == VT_NULL) return false;
    }
    return true;
}

/* FkAction of f for an UPDATE or a DELETE, now (defer_foreign_keys). */
int fk_action_of(const struct FkState *s, const ForeignKey *f, bool update);
/* The foreign keys that mean t, found anew, into s->refs: how many. */
size_t fk_count_refs(Db *db, const Table *t);
void fk_refs_clear(struct FkState *s);

/* ---- fkey_act.c ---- */
void fk_moves_free(FkMoves *m);
/* Is everything that a DELETE from t (or an UPDATE of keys of t) wants done
 * the same when it is done for all rows at once? one: it is one row; inside:
 * the statement is one of a trigger or an action, whose changes() nobody sees. */
bool fk_sets_ok(Db *db, const Table *t, bool update, bool one, bool inside);

/* ---- fkey_find.c ---- */
/* A child's value is the parent's if it is after it was given the type of
 * the parent's column (as the parent is looked up), under that collation.
 * How to say that where the columns' own types would not do it: */
typedef enum Match {
    MATCH_PLAIN,  /* key = column */
    MATCH_NUMBER, /* CAST(key AS NUMERIC) = column: a text column's "2.0" is 2 */
    MATCH_TEXT,   /* key = CAST(column AS TEXT): an untyped column's 2 is "2" */
    MATCH_AS_IS   /* key = +column: 2 is not "2" */
} Match;
Match fk_match_of(const Column *parent, const Column *child, Value key);
/* No conversion and the same collation for all of f's columns. */
bool fk_is_plain(const Table *parent, const Table *child, const ForeignKey *f, const int *cols);
/* The parent's row with the key vals (as its columns take and compare
 * them). many: others are asked for, too. */
bool fk_has_parent(Db *db, const Table *parent, const ForeignKey *f, const int *cols, const Value *vals, bool many, bool *yes, DbError *err);
/* A child row with the key vals, compared as the parent's columns do
 * (parent NULL: it is gone). */
bool fk_has_child(Db *db, const Table *child, const ForeignKey *f, const Table *parent, const int *cols, const Value *vals, bool *yes, DbError *err);
/* The error (false): a child's row without its parent; a parent's with a
 * child (restricts: ON … RESTRICT says so at once). */
bool fk_failed_key(Db *db, const Table *child, const ForeignKey *f, const Value *vals, DbError *err);
bool fk_failed_parent(Db *db, const Table *parent, const FkRef *r, const Value *vals, bool restricts, DbError *err);

#endif
