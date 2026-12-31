/* Internals shared by select.c, group.c and window.c: the result
 * collector (collect.c: DISTINCT, ORDER BY with its top-k heap,
 * LIMIT/OFFSET), grouping and window functions over kept rows.
 *
 * Ownership: Collector rows and keys live in the statement arena;
 * collector_free releases its heap vectors and sets. */
#ifndef MINIDB_SELECT_INT_H
#define MINIDB_SELECT_INT_H

#include "aggregate.h"
#include "exec_int.h"
#include "hashmap.h"
#include "keymap.h"
#include "keysort.h"

typedef VEC(Expr *) ExprList;
/* aggouter.c: may the subqueries in s's results, HAVING and ORDER BY hold
 * aggregates of s (then they have to be bound first)? Adds those in the
 * subqueries of e to calls, as s sees them. */
bool agg_in_subs(Select *s);
void agg_pull(Expr *e, ExprList *calls, Arena *a);

/* A query once it is bound: what running it takes. */
typedef struct ReadySelect {
    const Select *of;     /* (a copy of a Select has another's) */
    const SourceList *sl;
    ResultCol *rcs;       /* the result columns, * written out */
    int ncols;
    const char **names, **decl; /* … theirs, their columns' declared types, */
    int *affs, *colls;    /* affinities and collations */
    int *ref;             /* per ORDER BY term its result column (resolve_order; NULL: nothing to group, sort or make distinct) */
    bool grouped;
    ExprList wins;        /* the window functions */
    bool embeds;          /* a result or an ORDER BY term calls embed() */
    bool pins;            /* there may be something for pin_vectors to do */
    struct ReadySelect *as; /* it runs as this one, of another Select (antijoin.h) */
    bool made;            /* it reads json_each and the like, or a correlated subquery in FROM: rows made in each run */
} ReadySelect;
/* rerun.c: may s (a compound: all its cores) run again as it is bound? */
bool select_ready(const Select *s);
/* It reads rows that are made in each run; those of this run go. */
bool ready_makes_rows(const Select *s);
void ready_put_away(const Select *s);
/* Can it, after the first run that made r? (r->made: some of its rows are made
 * in each run; those of the first one stay, ready_keep_first.) */
bool ready_can_again(Db *db, const Select *s, ReadySelect *r);
void ready_keep_first(Db *db, const Select *s);
bool ready_again(Db *db, Select *s, RowSink *sink, DbError *err, EvalCtx *outer);
/* select.c, for it: a VALUES list's rows; LIMIT and OFFSET; the sink's begin. */
bool values_rows(Select *s, EvalCtx *ctx, const ReadySelect *r, RowSink *sink, bool bind, bool *more);
bool ready_limits(const Select *s, EvalCtx *ctx, int64_t *limit, int64_t *offset);
bool ready_begin(const ReadySelect *r, RowSink *sink);
/* subquery.c: run_select, and what the run took goes with it if s is ready
 * (the sink copies what it keeps). */
bool select_run(Db *db, Select *s, RowSink *sink, DbError *err, EvalCtx *outer);
/* compound.c: run_compound for a wrapper that is ready. */
bool compound_again(Db *db, Select *w, RowSink *sink, DbError *err, EvalCtx *outer);
/* ready.c, in this order: the result columns and WHERE bound (r has of and
 * sl); what the sink is told of the columns; the rest. */
bool ready_bind(Select *s, EvalCtx *ctx, ReadySelect *r);
bool ready_columns(Select *s, const RowSink *sink, EvalCtx *ctx, ReadySelect *r);
bool ready_kind(Select *s, EvalCtx *ctx, ReadySelect *r);
/* alike.c: a table of the query has so many rows that equal rows may come in
 * any order. */
bool reads_large(const SourceList *sl);
/* scanorder.c: WHERE (its AND chain w) holds `col = constant`: the column
 * (as EX_COLUMN has it) has one value in every row found, so an ORDER BY term
 * on it orders nothing (SQLite drops such terms, which also decides which way
 * it walks an index). */
bool where_fixes(const Expr *w, int col);
/* alike.c: no two rows of SELECT DISTINCT s are the same (r: kind known; only told of large tables). */
bool rows_differ(const Select *s, const ReadySelect *r);
/* Select.no_values: the results become constants (in SQLite, too, nobody works
 * them out: an error in them is none), and the rows need no order. */
/* s, whose FROM is open: its rows to sink (select.c). */
/* … bound (r); s and r stay as they are, so it may be done again. */
bool ready_rows(Select *s, ReadySelect *r, EvalCtx *ctx, int64_t limit, int64_t offset, RowSink *sink);
/* … by the ways for the nearest rows and groups first (groupbest.h, nearcap.h). */
bool select_rows(Select *s, ReadySelect *r, EvalCtx *ctx, int64_t limit, int64_t offset, RowSink *sink);
bool select_on(Db *db, Select *s, SourceList *sl, RowSink *sink, EvalCtx *ctxp);
bool ready_no_values(const Select *s, EvalCtx *ctx, ReadySelect *r);
/* Only embeds and pins. */
void ready_functions(const Select *s, ReadySelect *r);

/* A group of GROUP BY, or the only one without it. */
typedef struct Group {
    const Value *row; /* what bare columns are read from */
    Value *buf;       /* … a copy of the shared wide row (joins) */
    int64_t rowid;
    AggState *states; /* one per aggregate (agg_free) */
    Value *key;       /* the GROUP BY values */
} Group;

/* groupscan.c: the rows of a scan (after scan_narrow) into groups. */
typedef struct GroupScan {
    Scan *sc;
    const Select *s;      /* the GROUP BY terms and WHERE */
    Expr *const *calls;
    const AggKind *kinds;
    int nagg;
    int read;             /* so many of a row's first columns are read once the groups are made */
    int bare_agg;         /* the min() or max() whose row the bare columns come from (-1: the group's first row) */
    const int *coll;      /* the GROUP BY terms' collations (NULL: all BINARY) */
    bool copies;          /* column copies may be read instead of the rows */
    bool counts;          /* scan_counts: a row stands for Scan.alike */
    bool one_end;         /* scan_to_end: the first row that counts is the answer */
    bool runs;            /* the rows come sorted by the GROUP BY columns */
    int64_t first;        /* only so many groups are wanted, the first ones (0: all) */
    const struct JoinGroups *pre; /* the rows of one source stand for groups of its rows (NULL: no), */
    bool lost;            /* … whose states could not be added: nothing is known */
    bool borrowed;        /* … and are used as they are, until join_groups_end */
    struct Nearest *near; /* the rows come from here instead (nearest.c; NULL: no) */
    VEC(Group) groups;    /* in the order of their first rows; the caller frees them */
    size_t last;          /* … the last row's */
} GroupScan;
/* False with ctx->err set on an error (the groups so far are there). */
bool group_rows(GroupScan *g);
/* The scan's rows come sorted by s's GROUP BY columns (in_order: by the first one first). */
bool group_runs(const Scan *sc, const Select *s, bool in_order);
/* How many of a row's first columns e reads once the groups are made (all: not known). */
int group_columns_upto(const Expr *e, int all);
/* endrow.c: the group of a query without GROUP BY whose one aggregate, min() or max(), has other
 * columns beside it (bare), or gives one of several values that are equal but not the same, by the row that SQLite takes them from. *found: it is known. */
bool end_row(const Select *s, const SourceList *sl, EvalCtx *ctx, const Expr *call, AggKind kind, bool bare, Group *out, bool *found);
/* groupcut.c: of many groups only those that HAVING (on_keys, on_all: its two
 * parts, exec_int.h having_split) keeps, and that are not behind the first
 * `most` by the value of e, what the ORDER BY term by sorts (NULL: any). True:
 * HAVING need not be tested again; false: the groups are as they were. */
bool groups_cut(GroupScan *g, Expr *on_keys, Expr *on_all, const Expr *e, const OrderTerm *by, int64_t most);
void groups_free(GroupScan *g);

/* joingroups.c: a join whose rows are grouped before it is made. sc: s's
 * scan after scan_narrow. Not NULL: s and its source list are changed until
 * join_groups_end, and a new scan of s has to be made for group_rows. The source's
 * rows may pass by from the file (Scan.star_src). */
struct JoinGroups *join_groups_begin(Scan *sc, Select *s, Expr *const *calls, const AggKind *kinds, int nagg, bool only_parents);
/* … or (only_parents: in no other case), where each row of the one other table is a group with at most one of
 * those, FROM users u LEFT JOIN orders o ON o.user_id = u.id GROUP BY u.id:
 * nothing is changed, and group_rows gives each such row its states. */
bool join_groups_parents(const struct JoinGroups *j);
bool join_groups_by_parent(const struct JoinGroups *j, GroupScan *g);
/* Can the source Scan.star_src, in the file, be grouped so? */
bool join_groups_in_file(Scan *sc, const Select *s, Expr *const *calls, const AggKind *kinds, int nagg);
/* The current joined row into states st; false: it is a row like any other.
 * *lost: the states cannot be added. */
bool join_groups_add(const struct JoinGroups *j, const EvalCtx *ctx, AggState *st, bool *lost);
/* (parents: once nothing reads their groups any more.) */
void join_groups_end(struct JoinGroups *j);

/* subquery.c: a subquery whose only link to the query around it is one
 * AND term of WHERE, in = out: a column of its own, and one of that query. */
typedef struct SubKey {
    const Expr *in, *out;
    int coll;
    Expr *rest; /* the other terms (NULL: none) */
} SubKey;
bool sub_key(const EvalCtx *ctx, const Select *sub, SubKey *k);
/* A copy of sub to run once, without that term and ORDER BY. */
Select *sub_without_key(const EvalCtx *ctx, const Select *sub, const SubKey *k);
/* existsin.c: EXISTS among the AND terms of s's WHERE as IN (SELECT …), once,
 * where that is faster; scope: WHERE's. False: an error. */
bool exists_as_in(EvalCtx *ctx, Select *s, const SourceList *sl, const BindScope *scope);
/* Are the rows of its FROM the same for every row of the query around it:
 * no json_each(outer.j), no subquery there that looks out? (It has run.) */
bool sub_from_alone(const Select *sub);
/* The stored table that is item i of its FROM (NULL: something else). */
Table *sub_table(const EvalCtx *ctx, const Select *sub, int i);
/* What a subquery read of tables in the file goes (cold.h); its values v
 * stay. since: Db.cold_uses before it ran. */
void sub_release(EvalCtx *ctx, uint64_t since, Value *v, size_t n);
/* Runs d, a subquery for all rows around it at once, after running it for
 * some of them took `spent` ns. A join that takes far longer than that (all
 * pairs of two tables, of which each row wants few) is given up: *again is
 * how much more is to be spent before it is worth another try, else 0. */
bool sub_run_all(EvalCtx *ctx, Select *d, RowSink *sink, int64_t spent, int64_t *again);

/* sublookup.c: (SELECT name FROM t WHERE t.id = outer.c …), and count(*),
 * sum(x) … of the rows that an index finds, from the second row outside on.
 * 0: it is to be run; -1: an error. */
int sub_lookup(EvalCtx *ctx, const Expr *e, const Value **vals, size_t *n);

/* subgroups.c: (SELECT count(*) FROM t WHERE t.k = outer.c …) for every row
 * of the outer query: once running it for each has cost as much as one GROUP
 * BY t.k over all of t, that is done and its results are looked up. */
bool sub_groups_find(EvalCtx *ctx, const Expr *e, const Value **vals, size_t *n);
/* Is it still being found out whether that pays (Select.xspent)? */
bool sub_groups_wait(const Select *sub);
/* The subquery ran by itself, though its groups are there: for a key without
 * rows; v is the result of every such key. */
void sub_groups_none(const Select *sub, const Value *v, size_t n);
/* subranges.c: the same for several equalities, and with bounds on one value:
 * EXISTS (SELECT 1 FROM t WHERE t.k = outer.c AND t.x > outer.x), a
 * count(*) or sum() with such a WHERE, and … ORDER BY t.x DESC LIMIT 1. */
bool sub_ranges_find(EvalCtx *ctx, const Expr *e, const Value **vals, size_t *n);
bool sub_ranges_wait(const Select *sub);
/* What both keep outside the arena until the statement ends
 * (Db.sub_groups). */
typedef struct SubHeap {
    KeyMap keys;
    VEC(Value) results; /* … per key */
    VEC(int64_t) numbers; /* the keys that are integers */
    struct TextSet *held; /* another set of the statement (colset.c) */
} SubHeap;
/* w's terms without those that hold subqueries (NULL: none is left). */
Expr *where_plain_terms(Arena *a, Expr *w);
/* Does e read its own query's row alone (no outer column, no subquery, no
 * window)? */
bool sub_local(const Expr *e);

/* ORDER BY terms for compare_keys: NULLs first unless NULLS LAST / DESC. */
typedef struct SortSpec {
    const OrderTerm *terms;
    int n;
} SortSpec;
int compare_keys(const SortSpec *sp, const Value *a, const Value *b);
/* key_sort by terms, whose values by.vals gives. */
void sort_by_terms(KeySort by, const OrderTerm *terms, int nterms, KeyAt *a, size_t n);

/* Collects result rows for DISTINCT / ORDER BY / grouped queries, then
 * sorts and prints them. */
typedef struct Collector {
    Select *s;
    ResultCol *rcs;
    int ncols;
    int *ref;
    EvalCtx *ctx;
    VEC(SortRow) rows;
    KeyMap seen;
    BytesSet tseen; /* DISTINCT of one column: its texts (bytes in rows or the statement arena) */
    bool differ;    /* … the rows differ as they come */
    RowSink *to;    /* rows that are not sorted go there at once (NULL: at the end), */
    Value *now;     /* … each from here */
    /* ORDER BY … LIMIT without DISTINCT: keep only the best k rows in a
     * max-heap (worst on top), ties broken by arrival order (seq), which
     * gives the same rows and order as a stable sort of all rows */
    size_t k;              /* 0 = collect everything */
    bool big;              /* … without a heap: rows are kept as they come and cut down to the best k now and then, */
    const Value *cut;      /* … whose worst has these sort keys (NULL: not cut yet) */
    VEC(size_t) seqs;      /* parallel to rows when k > 0 */
    size_t seq;
    const Value *last;     /* the sort keys of the row collected last */
    bool sorted; /* the rows come in ORDER BY order: no keys, no sort (collector_sorted) */
    Value *keys;           /* room for one row's sort keys then */
    bool first_tells;      /* … of which the others cannot fail: the first alone may drop the row */
    int keep;              /* collector_keep: 1 + the width of a row to copy */
} Collector;
/* The last row comes after every row kept in the first n ORDER BY terms,
 * and the k best are together: rows sorted by those terms bring no better
 * one any more. */
bool collector_past(const Collector *c, int n);
/* The first sort key of the last of the best k rows, once there are so many:
 * no row that comes behind it is among them. */
const Value *collector_worst(const Collector *c);
/* vecnear.c: before scan_narrow of a join with ORDER BY e (the first term) LIMIT, whose
 * rows go to c: is e a distance between vectors of two of its tables, or a
 * score of one, the nearest first? Then sc's level of the second one asks c
 * how near its rows still have to be. */
void scan_near_pairs(Scan *sc, const Expr *e, const OrderTerm *by, const Collector *c);

bool same_column(const Expr *a, const Expr *b); /* a and b are the same column */
/* Is each ORDER BY term a result column? Then rows alike in the result are
 * alike in the order: a DISTINCT with a LIMIT needs to look at none that comes
 * after the last row kept, and may begin with the first ones. */
bool order_in_result(const Select *s, const ResultCol *rcs, int ncols, const int *ref);
void collector_init(Collector *c, Select *s, ResultCol *rcs, int ncols, int *ref, EvalCtx *ctx, int64_t limit,
                    int64_t offset);
void collector_free(Collector *c);
/* Evaluates the sort keys and the result columns for the current row (the
 * columns only if it can be among the best k). */
bool collect_row(Collector *c);
/* Before the first row, no result columns: what goes to the sink is the
 * rows themselves (kept_row), copied if width is not 0 (joins). */
void collector_keep(Collector *c, int width);
/* Before the first row, no DISTINCT: they come in ORDER BY order, only as
 * many as are wanted. */
void collector_sorted(Collector *c);
bool collector_finish(Collector *c, int64_t limit, int64_t offset, RowSink *sink);
/* *keep: the current row passes where (NULL: no WHERE). False on an error. */

/* scanorder.c: a one-table scan that nothing but a range on the same index
 * narrowed is made to yield its rows sorted by the plain columns cols (all
 * ascending, or all descending), when the first `keys` values of the first
 * one are in few of its rows: a query that needs only the first groups can
 * stop early. Leaves the scan as it was otherwise (false). */
bool scan_first_keys(Scan *sc, const Expr *const *cols, int n, bool desc, int64_t keys, const Expr *where);
/* scanorder.c, too (each says when at its definition): the rows come in
 * ORDER BY order (the scan may be made to walk an index); so many of its
 * first terms do; the first different rows are the answer. */
bool any_desc(const Select *s);
bool presorted_scan(const Select *s, const SourceList *sl, const ResultCol *rcs, const int *ref, Scan *sc, EvalCtx *ctx);
bool presorted_index(const Select *s, const SourceList *sl, const ResultCol *rcs, const int *ref, Scan *sc, EvalCtx *ctx);
bool distinct_first(const Select *s, const ResultCol *rcs, int ncols, const int *ref, Scan *sc, int64_t keep);
int sorted_prefix(const Select *s, const SourceList *sl, const ResultCol *rcs, const int *ref, Scan *sc, const EvalCtx *ctx, int64_t keep, bool *all);
/* subquery.c: the evaluator's SubqueryFn; binds the subqueries of s that
 * did not run. */
/* starjoin.c: the join s (grouped, or DISTINCT), planned as sc, as a query on
 * its large table alone; NULL: it is none. */
struct Star {
    Select *s;
    SourceList sl;
    ResultCol *rcs;
    ExprList wins;
    EvalCtx ctx;
};
bool star_likely(const SourceList *sl);
/* Before scan_narrow of a join whose largest table is in the file and may be read as a star's, or
 * grouped before the join (join_groups_in_file): 1 + that one (Scan.star_src), else 0. */
int star_in_file(Scan *sc, const Select *s, const ResultCol *rcs, int ncols, const int *ref, const ExprList *wins, const ExprList *calls, const AggKind *kinds);
struct Star *star_begin(Scan *sc, Select *s, const ResultCol *rcs, int ncols, const int *ref, const ExprList *wins);
/* … on table k alone; near_ns > 0: for its rows nearest to something (few of
 * them may pass), which another way finds in about so long. */
struct Star *star_of(Scan *sc, int k, double near_ns, const Select *s, const ResultCol *rcs, int ncols, const int *ref, const ExprList *wins);
/* The nearest rows of the join s on the table of the vectors alone (j), where
 * the others have one row for each of its rows: their columns in WHERE have
 * copies like its own. NULL: it is none, or not worth it (yet). sorts_most:
 * as the scan of the join has it (its plan is kept). */
struct Star *star_near(const Select *s, const SourceList *sl, EvalCtx *ctx, const ResultCol *rcs, int ncols, const int *ref, const ExprList *wins, const JoinTopk *j, int64_t sorts_most);
/* Is e, what the join sc is sorted by, a value from beside the large table? */
bool star_sorts(const Scan *sc, const Expr *e);
/* … a query on one table whose subqueries, asked for each row, are lookups
 * (calls: its aggregates, or NULL: rows). */
struct Star *star_alone(const Select *s, const SourceList *sl, EvalCtx *ctx, const ResultCol *rcs, int ncols, const int *ref, const ExprList *wins, const ExprList *calls);
/* sublookup.c: is e, which ran before, `SELECT res FROM t WHERE by = key AND
 * rest …` that finds one row at most? (By a key, or in a table of at most
 * `most` rows by a column whose values are found different. res NULL: EXISTS) */
typedef struct SubOneRow {
    const Source *src;
    Table *t;
    int by;           /* -1: the rowid */
    const Expr *key, *res;
    Expr *const *rest;
    int nrest;
} SubOneRow;
bool sub_one_row(const EvalCtx *ctx, const Expr *e, size_t most, SubOneRow *q);
bool subquery_hook(EvalCtx *ctx, const Expr *e, size_t max, const Value **vals, size_t *n);
bool check_unrun_select(EvalCtx *ctx, Select *s);

/* group.c: an aggregate call in e (not one inside a window function's
 * own arguments only); the query with GROUP BY or aggregates. */
bool has_aggregate(const Expr *e);
bool select_grouped(Select *s, const SourceList *sl, ResultCol *rcs, int ncols, int *ref, EvalCtx *ctx,
                    ExprList *wins, int64_t limit, int64_t offset, RowSink *sink);
/* … if ORDER BY takes the groups by their nearest rows' distances and a search
 * finds those of the LIMIT: *done, else nothing was given to sink. */
bool grouped_near(Select *s, const SourceList *sl, ResultCol *rcs, int ncols, int *ref, EvalCtx *ctx,
                  ExprList *wins, int64_t limit, int64_t offset, RowSink *sink, bool *done);
/* groupbind.c: GROUP BY and HAVING bound (again: as they are), the calls of
 * aggregates added to calls, which is freed if it fails. */
bool group_bind(Select *s, const SourceList *sl, ResultCol *rcs, int ncols, const int *ref, EvalCtx *ctx, ExprList *calls);

/* lead.c: what ORDER BY's first term is; NULL: there is none, or one with
 * NULLS …; the source of the join s that leads for the order of e, *col its
 * column (-1: none can); and about how many of its rows, the first ones, it
 * takes until `most` come through the join, as far as the other tables' own
 * conditions tell (0: too many, or not to be told). */
const Expr *lead_term(const Select *s, const ResultCol *rcs, const int *ref);
int lead_source(const Select *s, const SourceList *sl, const Expr *e, const EvalCtx *ctx, int64_t most, int *col);
/* The conditions on source k alone of the join sc (its terms are known), without subqueries but for x IN (SELECT …) whose
 * values are the same for all rows: these are kept for the join. */
const Expr *lead_own_terms(const Scan *sc, int k);
/* Is the second term of ORDER BY, if there is one, the rowid of source k, in the direction of the first (as the rows of an index come)? */
bool order_then_rowid(const Select *s, const SourceList *sl, const ResultCol *rcs, const int *ref, int k);
int64_t lead_rows_needed(const Select *s, const SourceList *sl, EvalCtx *ctx, int k, int64_t most);
/* The first rows in ORDER BY's order of a join of tables in the
 * file, into c: 1; 0: not this way (c is empty), -1: an error. */
int lead_join(Select *s, const ReadySelect *r, EvalCtx *ctx, int64_t most, Collector *c);
/* The same for a LIMIT without ORDER BY: rows of the first ones of the table that SQLite's
 * loops begin with go to sink. */
int lead_plain(const Select *s, const ReadySelect *r, EvalCtx *ctx, int64_t limit, int64_t offset, RowSink *sink);
/* So many rows lead at first (four times as many while too few come through). */
static inline int64_t lead_take(int64_t most) { return most + most / 2 + 12; }
/* … of tables in memory: sc is the join's scan, narrowed; if 0, it still is. */
int lead_scan(Scan *sc, Select *s, const ReadySelect *r, int64_t most, Collector *c);
/* The rows of join sc, whose loops have an order of their own (Scan.
 * sqlite_ord): sorted by ORDER BY and then as SQLite's loops give them, by
 * the rowids of its tables. */
bool join_sorted(const Select *s, const ReadySelect *r, EvalCtx *ctx, Scan *sc, int64_t limit, int64_t offset, RowSink *sink);

/* lead.c: the same for a grouped query whose groups are each of one row of a
 * table: sc begins with the first take rows of that. */
typedef struct GroupLead {
    int64_t take; /* (0: not this way) */
    bool narrowed; /* scan_narrow was called; */
    bool leads;    /* … the scan visits only the first rows of a table in memory; */
    bool part;     /* … there are more rows than those read; */
    bool again;    /* … and too few groups came of them; */
    int64_t next;  /* … so many rows may give enough of them (of one table) */
    int64_t few;   /* with HAVING: look for the first so many groups before all (0: at all) */
} GroupLead;
void lead_groups(GroupLead *l, Scan *sc, const Select *s, const ResultCol *rcs, int ncols, const int *ref, int64_t most);

/* A row kept for window functions: the source row (copied for joins),
 * and the aggregate values of its group (grouped queries). */
typedef struct WinRow {
    const Value *row;
    int64_t rowid;
    const Value *agg;
} WinRow;
typedef VEC(WinRow) WinRows;

/* window.c: the window functions of wins over the n kept rows, then the
 * rows through the collector; select_windowed keeps the rows of a plain
 * (ungrouped) query first. */
bool window_finish(Select *s, ResultCol *rcs, int ncols, int *ref, EvalCtx *ctx, ExprList *wins, const WinRow *rows,
                   size_t n, int64_t limit, int64_t offset, RowSink *sink);
bool select_windowed(Select *s, const SourceList *sl, ResultCol *rcs, int ncols, int *ref, EvalCtx *ctx,
                     ExprList *wins, int64_t limit, int64_t offset, RowSink *sink);
enum { WK_ROW_NUMBER, WK_RANK, WK_DENSE_RANK, WK_PERCENT_RANK, WK_CUME_DIST, WK_NTILE, WK_LAG, WK_LEAD,
       WK_FIRST_VALUE, WK_LAST_VALUE, WK_NTH_VALUE, WK_AGG };
int window_kind(const Expr *call);
/* ready.c: the calls of window functions in e, each written once. */
void window_calls(Expr *e, ExprList *out);
/* The window that is done first: the last one that no function before it has,
 * or that of the first function, if ORDER BY names what that gives. */
const WindowSpec *window_first(const ExprList *wins);
/* Are the windows of two calls one (for SQLite)? */
bool window_same(const Expr *a, const Expr *b);

/* pinvec.c: in the distances of a bound query, a query vector that is the
 * same for every row of this run (a scalar subquery's, an enclosing
 * query's, a one-row table's) becomes a constant until unpin_vectors. */
typedef struct Pin {
    Expr **at;
    Expr *was;
} Pin;
typedef VEC(Pin) Pins;
/* False: there is nothing for it in s, whatever the rows are. */
bool may_pin(const Select *s, const SourceList *sl, const ResultCol *rcs, int ncols);
void pin_vectors(EvalCtx *ctx, const SourceList *sl, const Select *s, const ResultCol *rcs, int ncols, Pins *pins);
void unpin_vectors(Pins *pins);

/* wintop.c: which rows the window functions wins of s need, if not all:
 * the first `first` by the terms `by` (PARTITION BY, then ORDER BY; -1: no),
 * or the first `each` of each partition (0: no; ties: and those equal to the
 * last one). False: all. */
typedef struct WinNeed {
    int64_t first, each;
    bool ties;
    const OrderTerm *by;
    int nby, npart;
} WinNeed;
bool window_need(const Select *s, const SourceList *sl, const ResultCol *rcs, const int *ref, const ExprList *wins,
                 int64_t limit, int64_t offset, Arena *a, WinNeed *need);
bool window_first_of_each(Select *s, const SourceList *sl, EvalCtx *ctx, const WinNeed *need, WinRows *rows);
/* … will the first rows of all partitions together do, as the query around it
 * wants those that come first (Select.rn_lead) by the window's own order? */
bool window_leads(const Select *s, EvalCtx *ctx, const WinNeed *need);
/* nearest.c: the rows window_first_of_each needs if they are the nearest of
 * one table for each row of another (NULL: not so); each stands in ctx->row
 * and satisfies WHERE. */
struct Nearest *nearest_begin(Select *s, const SourceList *sl, EvalCtx *ctx, const WinNeed *need);
bool nearest_next(struct Nearest *x, bool *ok);
/* Every condition reads one of the two tables, but for *out that leave out one
 * row of source b at most (b.id <> a.id). */
bool nearest_apart(const Scan *sc, int b, int *out);
/* The n terms t make each row of source k a partition of its own. */
bool nearest_one_row_each(const SourceList *sl, int k, const OrderTerm *t, int n);
void nearest_end(struct Nearest *x);
/* select.c: the first k rows of s (its FROM and WHERE) by these terms, in
 * that order. */
bool select_first_rows(Select *s, const SourceList *sl, EvalCtx *ctx, const OrderTerm *by, int nby, int64_t k, WinRows *rows);
/* A scan of all of them for a stable sort by these terms: rows equal in
 * them come in the order they have in SQLite, which may walk an index. */
void scan_to_sort(Scan *sc, Select *s, const SourceList *sl, EvalCtx *ctx, const OrderTerm *by, int nby);
/* The terms a window sorts by: PARTITION BY, then ORDER BY. */
const OrderTerm *window_terms(const WindowSpec *w, Arena *a);

#endif
