/* How a level of a join finds its rows: what access.c shares with joinor.c,
 * which finds them by several of these ways, one per side of an OR. */
#ifndef MINIDB_ACCESS_INT_H
#define MINIDB_ACCESS_INT_H

#include "colspans.h"
#include "exec_int.h"
#include "hashjoin.h"
#include "joinkeys.h"
#include "joinrange.h"

#include <stdint.h>

typedef enum { LP_SCAN, LP_SIDES, LP_NEAR, LP_MATCH, LP_RANGE, LP_HASH, LP_INDEX, LP_ROWID } PathKind; /* later = preferred */
typedef enum { LM_ALL, LM_RANGE, LM_LIST } RoundMode;

struct LevelPath {
    PathKind kind;
    int col;                  /* LP_INDEX: column of the level's table */
    const Expr *key;          /* LP_ROWID / LP_INDEX: the other side of the = */
    bool to_num, to_text;     /* convert the key as the comparison does */
    ColFinder finder;         /* LP_INDEX: many lookups */
    bool nulls;               /* LP_INDEX: … of an IS: a NULL finds the NULLs */
    const Expr *term;         /* LP_ROWID / LP_INDEX: … of this condition, true for exactly the rows found */
    KeyedLevel *keyed;        /* LP_INDEX: … by several columns instead */
    JoinHash *hash;           /* LP_HASH */
    struct LevelPath *other;  /* LP_INDEX: the key is a constant that many rows have: from the third start on by a hash table */
    RangeLevel *range;        /* LP_RANGE: rows between two values (joinrange.h) */
    struct NearLevel *near;   /* LP_NEAR: rows near a vector (vecscan.h) */
    struct NearLevel *close;  /* LP_INDEX, LP_HASH: … of those that it finds */
    struct SidesLevel *sides; /* LP_SIDES: rows by one side after the other of an OR (joinor.c) */
    struct MatchLevel *match; /* LP_MATCH: rows that match a text (exec_int.h; term: exactly those) */
    uint32_t mask;            /* LP_SCAN, LP_NEAR, LP_RANGE by rowids: terms on this table alone (early_own), tested on all its rows when it starts again */
    int starts;
    size_t work;              /* LP_NEAR: rows looked at so far, about */
    const uint32_t *own;      /* … the rows that pass, nown of them */
    size_t nown;
    struct LevelBounds *bounds; /* other conditions, tested on the rows it finds (joinbounds.h; NULL: none); */
    bool cut;                 /* … which left some out in this round */
    int *by, nby;             /* SQLite reads the level through an automatic index: rows come in the order of these columns … */
    uint32_t *order;          /* … made when the level first starts: every row's position */
    uint32_t *rank;           /* … and, for some rows of it, its inverse */
    /* candidates of the level's current round */
    RoundMode mode;
    size_t from, to;          /* LM_RANGE: row positions [from, to) */
    const uint32_t *list;     /* LM_LIST: n row positions */
    size_t n;
    uint32_t *sorted;         /* … in the order of Scan.by_key: room for them */
    const uint32_t *walk;     /* … or all rows */
    size_t room;
};

/* ---- access.c ---- */

/* The best way to find level k's rows by the condition w alone (AND terms);
 * false: none does. */
bool level_path_for(Scan *sc, int k, const Expr *w, LevelPath *p);
/* p's rows for the current rows of the levels before (mode, from … n). */
void level_path_rows(Scan *sc, int k, LevelPath *p);
/* What p looks up, for EXPLAIN. */
void level_path_describe(const Scan *sc, int k, const LevelPath *p, char *buf, size_t size);

/* ---- joinor.c ---- */

/* An OR (or an IN list) among the conditions on level k each of whose sides
 * finds rows; NULL: none. */
struct SidesLevel *sides_level_find(Scan *sc, int k);
/* About how many rows it finds for each of the levels before. */
double sides_level_expected(const Scan *sc, int k, const struct SidesLevel *o);
/* The rows of all sides, each once; false: any row may be one. */
bool sides_level_rows(Scan *sc, int k, struct SidesLevel *o, const uint32_t **list, size_t *n);
void sides_level_note(const Scan *sc, int k, const struct SidesLevel *o, const char *outer);

#endif
