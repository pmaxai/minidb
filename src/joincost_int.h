/* The parts of the planner of loops (joincost.c) that its files share:
 * jointerms.c (what WHERE and ON can find rows by), joinloops.c (the ways to
 * go through one table and what they cost), joincost.c (the order of the
 * tables). Costs and rows are logarithms, 10 * log2(x) in integers ("L"). */
#ifndef MINIDB_JOINCOST_INT_H
#define MINIDB_JOINCOST_INT_H

#include "exec_int.h"

#include <stdint.h>

enum {
    N_ROWS = 200,       /* L: every table has about 2^20 rows */
    N_LOG = 43,         /* L: log2 of that */
    ZERO = 1000,        /* Table.expected: L + this */
    MOST = 320,         /* L: no query is thought to give more */
    TERMS = 56, LOOPS = 120, WANTED = 8, KEEP = 12,
    PLANNED = 8         /* tables in the search */
};

/* L of x, from its leading four bits. */
static inline int jc_l(uint64_t x) {
    static const unsigned char part[8] = {0, 2, 3, 5, 6, 7, 8, 9}; /* 10 * log2(1 + i / 8) */
    if (x < 2) return 0;
    const int top = 63 - __builtin_clzll(x);
    return 10 * top + part[(top >= 3 ? x >> (top - 3) : x << (3 - top)) & 7];
}

/* L of the sum: a + round(10 * log2(1 + 2^(-(a - b) / 10))) for a >= b. */
static inline int jc_sum(int a, int b) {
    static const unsigned char more[32] = {10, 10, 9, 9, 8, 8, 7, 7, 7, 6, 6, 6, 5, 5, 5, 4, 4, 4, 4, 3, 3, 3, 3, 3, 3, 2, 2, 2, 2, 2, 2, 2};
    if (a < b) {
        const int t = a;
        a = b;
        b = t;
    }
    return a - b < 32 ? a + more[a - b] : a - b < 50 ? a + 1 : a;
}

/* L of log2(x), x given as L. */
static inline int jc_log(int x) { return x <= 10 ? 0 : jc_l((uint64_t)x) - 33; }

/* A way to find rows by a condition: column = key and the like. */
typedef struct Handle {
    int src, col;   /* the column (the table's number of columns: its rowid) */
    enum { H_NONE, H_ABOVE, H_BELOW, H_BETWEEN, H_EQ, H_IN } how;
    uint32_t need;  /* the tables the other side names */
    bool index;     /* a declared index could look it up (its collation, no conversion of the column) */
    int coll;       /* of the comparison */
    bool autos;     /* an automatic one */
    int many;       /* IN: L of the number of values */
    bool other;     /* =: a value of another affinity than the column's, which is not taken to be one value then */
    bool null, is;  /* IS NULL (H_EQ), IS NOT NULL (H_ABOVE: all from the first value on); IS a value */
} Handle;

typedef struct Term {
    const Expr *w;
    Handle h[2];
    uint32_t reads; /* the tables it names (a LEFT JOIN's ON: also that table) */
    int outer;      /* from the ON of this LEFT JOIN item (0: a condition on the result) */
    int lowers;     /* L: the rows by so much, when no loop uses it */
    bool said;      /* the statement says how likely it is, likelihood(x, 0.1) or unlikely(x): */
    int odds;       /* … L of that (-40) */
    bool eq, small; /* = with a column on a side; with a constant from -1 to 1 (thought to hold for more rows) */
    bool derived;   /* follows from others (access_derive) */
    int of;         /* … from that one alone, which a loop that uses this one has used, too (its number + 1, or 0) */
} Term;

typedef enum { BY_NOTHING, BY_ROWID, BY_INDEX, BY_ONE_ROW, BY_SIDES } LoopOrder;

typedef struct Loop {
    int src;
    uint32_t need;         /* tables placed before it */
    uint64_t terms;        /* conditions it finds rows by; */
    uint64_t halves;       /* … a BETWEEN by one side */
    int setup, run, out;   /* L */
    int odd;               /* … by which its rows differ from what so many columns of an index usually find (Term.odds) */
    int less;              /* … by which a partial index is thought to have fewer rows than the table */
    bool autos;            /* an automatic index */
    bool ours;             /* … that SQLite would not make */
    bool finds, ranges;    /* by = or IN; by < … */
    bool not_null;         /* … only by x IS NOT NULL */
    LoopOrder order;
    const TableKey *key;   /* an index; BY_INDEX: its first neq columns are fixed */
    int neq;
    bool unique;           /* key allows no two rows alike */
    bool nulls;            /* … but one of its first columns is found by IS */
    int sort;              /* the index's number, if what is to be sorted has a column of it, or 0 */
    int width;             /* L of its entries' */
    const Expr *sides;     /* BY_SIDES: the OR */
    bool covers;           /* … which hold all the query needs of the table */
    bool by_item;          /* … if they do: not by columns alone, but by an expression that is indexed */
} Loop;

typedef struct Wanted {
    const Expr *e[WANTED];
    bool desc[WANTED];
    bool ends[WANTED]; /* NULLs at the other end than an index has them: only its first open column gives that */
    uint32_t reads[WANTED];
    int n;
    int term[WANTED]; /* GROUP BY: which of its terms this is */
    bool cut;   /* there are more */
    bool any;   /* GROUP BY, DISTINCT: the terms in any order */
    bool group; /* … each in any direction */
    const Expr *const *by; /* GROUP BY's terms, or DISTINCT's that SQLite makes groups of (nby of them), else NULL */
    int nby;
    bool lists; /* a column that a list of values is looked up for counts as one with one value */
    bool fewer; /* rows to be sorted are half of them: DISTINCT */
    int limit;  /* L of ORDER BY's constant LIMIT, or -1 */
} Wanted;

typedef struct Path {
    uint32_t placed;
    int cost, unsorted, rows;
    int sorted; /* leading wanted terms the rows come sorted by; -1: all so far, the rest is open */
    uint32_t turned; /* … if these levels are walked backwards */
    unsigned char loop[PLANNED];
} Path;

/* The cheapest ways to go through a side, by the tables they need first. */
typedef struct Costs {
    int n;
    struct Cost {
        uint32_t need;
        int run, out;
    } a[3];
} Costs;
void jc_cost_add(Costs *c, uint32_t need, int run, int out);

/* Columns that WHERE or an inner join's ON says equal a constant: SQLite puts
 * the constant in their place wherever else these name them. */
typedef struct FixedCols {
    const Scan *sc;
    const Expr *at[16]; /* where it says so */
    int n;
    bool blob;          /* one has no affinity: such columns only as a side of a comparison */
} FixedCols;

typedef struct Plan {
    const Scan *sc;
    const Expr *where;
    int n;
    FixedCols fixed;
    Term t[TERMS];
    int nt;
    Loop l[LOOPS];
    int nl;
    Wanted want;
    int rows[PLANNED]; /* L: the rows of each table (a stored subquery's by what it does, all others N_ROWS) */
    bool raw;          /* conditions that no loop uses drop no rows */
    struct Costs *side; /* a side of an OR (joinsides.c): only what the ways that find rows cost counts (NULL: no) */
    bool own;          /* the order of the rows does not show: no need to follow each of SQLite's guesses */
} Plan;

/* ---- jointerms.c ---- */

/* The column of source s that e is (its number of columns: the rowid), or -1. */
int jc_column(const Scan *sc, int s, const Expr *e);
/* joinitems.c: the number of an expression that is an item of an index of source s (-1: it is none); index
 * number i of n as a key (NULL: not for us), whether it has all that the query reads; such a key in a with the values that its order goes
 * by (NULL: there are none; others stay as they are). */
int jc_item(const Scan *sc, int s, const Expr *e);
const TableKey *jc_item_key(const Plan *p, int s, const struct XPath *x, int n, int i);
bool jc_item_covers(const Plan *p, int s, const struct XPath *x, bool *by_item);
const TableKey *jc_item_values(const Scan *sc, int s, Arena *a, const TableKey *k);
/* The conditions on source s alone that find its rows, as a query of it alone has them (NULL: none): do they imply a partial index's? */
const Expr *jc_own_where(const Plan *p, int s);
/* The conditions in w's AND chain (outer: a LEFT JOIN's ON). */
void jc_add_terms(Plan *p, const Expr *w, int outer, bool derived);
const Expr *jc_parsed(Arena *a, const Expr *w); /* … what SQLite plans with instead */
/* … Plan.fixed, before all others. */
void jc_find_fixed(Plan *p, const Expr *w);
/* The tables whose columns e, in a condition of WHERE or an inner join, names. */
uint32_t jc_reads(const Plan *p, const Expr *e);
/* Is e, the right side of a comparison there, a constant in truth? */
bool jc_is_fixed(const Plan *p, const Expr *e);
/* What follows from the ORs and the lists of row values among them, as SQLite sees it (after all others). */
void jc_more_terms(Plan *p);
/* May the condition find rows of source s? */
bool jc_for_source(const Plan *p, const Term *t, int s);
/* How t finds rows of source s by column c and an index on it, or NULL. */
const Handle *jc_handle(const Term *t, int s, int c);
/* x IS NULL, x IS NOT NULL. */
bool jc_is_null(const Expr *w);

/* joinwant.c: fills p->want by the query's ORDER BY, GROUP BY, DISTINCT and LIMIT. */
void jc_find_wanted(Plan *p);

/* ---- joinloops.c ---- */

/* What index k (NULL: none) of t sorts by: its columns, then the rowid (ncols),
 * WITHOUT ROWID the PRIMARY KEY's columns that it does not have (up to
 * their collation). */
typedef struct SortCol {
    int col, coll;
    bool desc;
} SortCol;

enum { SORT_COLS = 64 };
int jc_sort_columns(const Table *t, const TableKey *k, SortCol *c);
/* The column of source s that the wanted term i is, in whatever collation. */
int jc_wanted_column(const Plan *p, int s, int i);
/* Does an entry of index k hold all that the query reads of s? */
bool jc_covered(const Source *s, const TableKey *k);
/* Adds the loops over source s to the plan. */
void jc_source_loops(Plan *p, int s);
/* … one, if no other is better. */
void jc_add_loop(Plan *p, Loop l);
/* joinsides.c: … and those by all sides of an OR. */
void jc_side_loops(Plan *p, int s);
/* … how the rows of such a loop inside a join come once the tables `placed`
 * have a row; NULL: not known. */
const struct OrOrder *jc_side_order(const Plan *p, const Loop *l, uint32_t placed);

#endif
