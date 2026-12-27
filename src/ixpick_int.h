/* Shared by ixterms.c (conditions of WHERE and what they do for an index),
 * ixpick.c (which index a scan takes) and ixor.c (several for an OR). All
 * of it lives on the stack or in the statement arena. */
#ifndef MINIDB_IXPICK_INT_H
#define MINIDB_IXPICK_INT_H

#include "narrow_int.h"
#include "xvals.h"

enum { ROWID = -1, EXPRESSION = -2 };

enum { OR_ARMS = 6 };

typedef struct Term {
    const Expr *w;      /* the condition */
    const Expr *in;     /* T_IN: it, or a list made of an OR (x = 1 OR x = 2) */
    const Expr *e;      /* its side on the table (NULL: not usable): */
    int col;            /* … that column, ROWID or EXPRESSION */
    enum { T_EQ, T_IN, T_RANGE } how;
    int coll, aff;
    const Expr *eq, *lo, *hi; /* the other sides */
    bool lo_strict, hi_strict;
    const Expr *orlo[OR_ARMS], *orhi[OR_ARMS]; /* bounds that the sides of an OR have in common (ix_or_bounds): the */
    bool orlos[OR_ARMS], orhis[OR_ARMS];       /* … smallest of lo, the greatest of hi (…s: strict); lo, hi: any */
    int norlo, norhi;
    bool like;          /* the start of a LIKE or GLOB pattern (lo: the pattern): texts between two; only an index without numbers and blobs */
    int converts;       /* values of its side that the comparison converts (XV_…): only an index that has none of them */
    bool ready;         /* the values are made: */
    bool none;          /* … no row can match (a NULL) */
    bool exact;         /* … a row matches exactly if its value is among them */
    Value v, lov, hiv;
    Value *list;        /* T_IN: sorted, each once */
    int nlist;
} Term;

typedef struct Terms {
    Term t[AND_TERMS];
    int n;
    bool all;           /* these are all of WHERE */
    Arena *arena;
} Terms;

/* An index: one of the table's column indexes, or one that needs values of
 * its own (xvals.h). Both NULL: the rowids. */
typedef struct Index {
    const TableKey *k;
    const XPath *xp;
    bool unique;
    bool automatic; /* (Table.auto_keys) */
    int n; /* items */
} Index;

/* A way to find rows. */
typedef struct Pick {
    Index ix;
    int n;              /* its first items with one value or a list: by terms at[0..n) */
    int in;             /* the one with the list (-1: none) */
    bool range;         /* the next item (after the last: the rowid) is bounded: by all bounds on it */
    bool whole;         /* a partial index without conditions on its items */
    uint32_t on_items;  /* the terms on its items, */
    uint32_t holds;     /* … those that are the condition of a partial index, */
    uint32_t used;      /* … both */
    int est;            /* 10 * log2 of the rows expected */
    unsigned char at[AND_TERMS];
} Pick;

typedef struct Found {
    const uint32_t *pos; /* NULL: the rows [from, from + n) */
    size_t n, from;
} Found;

enum { ALL = 200 }; /* (SQLite: every table has about 2^20 rows) */

/* e as a side of the condition x that depends on the row (x->e, col, aff):
 * a column, or with exprs any expression. */
bool ix_own_side(const Expr *e, const Table *t, bool exprs, Term *x);
/* The AND terms of where. exprs: conditions on expressions count, too
 * (there are indexes that may have them). */
void ix_terms(Arena *a, const Expr *where, const Table *t, bool exprs, Terms *ts);
/* … of w[0..n). */
void ix_terms_of(Arena *a, const Expr *const *w, int n, const Table *t, bool exprs, Terms *ts);
/* Every OR among ts whose sides all bound column col in the same direction,
 * as `at < x OR at = x AND id < y` (the next page of a list by at and id),
 * is a range on it, too. It decides which index a scan takes, which may
 * show in the order of its rows: for an ORDER BY col. */
void ix_or_bounds(Arena *a, const Table *t, int col, Terms *ts);
/* Is e, a side of a condition or an ORDER BY term, col its column, item j
 * of ix (the last + 1: the rowid), both under collation coll? */
bool ix_is_item(const Table *t, const Expr *e, int col, int coll, const Index *ix, int j);
/* The term number that fixes item j, else one with a list (*list), else -1. */
int ix_fixes(const Table *t, const Terms *ts, const Index *ix, int j, bool *list);
/* The bounds on item j: a set of terms; *both: a lower and an upper one. */
uint32_t ix_bounds(const Table *t, const Terms *ts, const Index *ix, int j, bool *both);
/* What the conditions do for index ix (nothing: Pick.used 0). */
Pick ix_pick(const Table *t, const Terms *ts, Index ix);
/* All that they do for t's indexes (xp: xpaths_of) and rowids: how many,
 * at most PICKS - 1. */
enum { PICKS = 32 };
int ix_picks(const Table *t, const XPath *xp, int nxp, const Terms *ts, Pick *out);
/* t's index number i (keys, others, automatic ones, those with values of
 * their own: nxp of them); false after the last. */
bool ix_at(const Table *t, const XPath *xp, int nxp, size_t i, Index *ix);
/* The tightest of the bounds in set (false: nothing lies between them). */
bool ix_tighten(const Terms *ts, uint32_t set, KeyProbe *q);
/* The rows p finds; false if it cannot now. */
bool ix_find(Scan *sc, Table *t, Terms *ts, const Pick *p, Found *f);
/* The prefixes (colidx_prefix) that the rows p finds have in the first two
 * items of its index: lists of ranges, a row has to be in one; none: no
 * row can match. A superset. False if a value is not to be had. */
typedef struct KeyPair {
    uint64_t lo0, hi0, lo1, hi1;
    const Value *lo[2], *hi[2]; /* the values behind them; one pointer for both: this value (NULL: no bound, or only the prefixes are known) */
    bool lo_strict, hi_strict;  /* … of the item with bounds */
} KeyPair;
bool ix_pairs(Scan *sc, Table *t, Terms *ts, const Pick *p, KeyPair **out, int *n);
/* The rows with these values in the first items (b NULL: only one). */
KeyPair ix_pair(const Value *a, const Value *b);
/* Sorts k and leaves each once; returns how many. */
int ix_pairs_sort(KeyPair *k, int n);
/* 10 * log2 of n; rows left of `rows` (such a number) by bounds. */
int ix_log(uint64_t n);
int ix_bounded(int rows, bool both);
/* EXPLAIN's name of an index, and its text of p's conditions. */
void ix_name(const Table *t, const Index *ix, char *buf, size_t n);
const char *ix_conditions(const Table *t, const Terms *ts, const Pick *p, Arena *a);
/* The rows that one of the sides of an OR in ts (of WHERE's other terms,
 * too) lets through, each by an index: ascending positions. most: give up
 * past so many. *how: EXPLAIN's text (NULL: nobody asks). */
bool ix_find_or(Scan *sc, Table *t, const Terms *ts, size_t most, Found *f, const char **how, bool *tested);

#endif
