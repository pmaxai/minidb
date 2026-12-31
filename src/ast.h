/* Syntax tree produced by the parser and read by planner and executor.
 *
 * Ownership: every node and every string in the tree lives in the
 * statement arena; nothing here is freed individually. */
#ifndef MINIDB_AST_H
#define MINIDB_AST_H

#include <stdbool.h>
#include <stdint.h>

#include "util.h"
#include "value.h"

typedef enum {
    EX_LITERAL,
    EX_COLUMN,     /* [table.]name */
    EX_UNARY,      /* op a */
    EX_BINARY,     /* a op b */
    EX_FUNC,       /* name(args) */
    EX_STAR,       /* * or table.* in a result list */
    EX_IN,         /* a [NOT] IN (args) */
    EX_BETWEEN,    /* a [NOT] BETWEEN b AND c */
    EX_LIKE,       /* a [NOT] LIKE|GLOB b [ESCAPE c] */
    EX_CASE,       /* CASE [a] WHEN args[2i] THEN args[2i+1] ... [ELSE b] END */
    EX_CAST,       /* CAST(a AS type): cast_aff */
    EX_SUBQUERY,   /* (SELECT …): sub */
    EX_EXISTS,     /* EXISTS (SELECT …): sub */
    EX_MATCH,      /* a MATCH b: a = an fts5 table's name (bound to its row) */
    EX_FTS_AUX,    /* bm25(t, weights…) or t's hidden rank column (bind.c) */
    EX_COLLATE,    /* a COLLATE name: coll (comparisons of a use it) */
    EX_ROW,        /* (x, y, …): a row value, args; only where rown allows it */
    EX_LOOKUP,     /* dim: a column of the row of another table whose key is a's value (starjoin.c) */
    EX_ROWCMP,     /* a op b on row values of rown values each (op: =, <>, <, <=, >, >=, IS, IS NOT) */
} ExprKind;

/* EX_FTS_AUX functions */
enum { FTS_FN_BM25 = 1, FTS_FN_RANK, FTS_FN_HIGHLIGHT, FTS_FN_SNIPPET };

typedef enum {
    OP_NONE = 0,
    /* binary */
    OP_OR, OP_AND,
    OP_EQ, OP_NE, OP_IS, OP_ISNOT,
    OP_LT, OP_LE, OP_GT, OP_GE,
    OP_BITAND, OP_BITOR, OP_SHL, OP_SHR,
    OP_ADD, OP_SUB, OP_MUL, OP_DIV, OP_MOD,
    OP_CONCAT,
    OP_PTR, OP_PTR2,      /* -> and ->> (JSON) */
    /* unary */
    OP_NOT, OP_NEG, OP_POS, OP_BITNOT,
    OP_PLAIN,             /* the value of a folded subquery's column: a JSON text is a text then (fold.c) */
} OpKind;

/* Expr.in: x IN (…) membership set (eval.c). */
struct InCache {
    const void *src;   /* the values seen last (identity; run: Select.out_run, if they are in Select.out) */
    size_t n;
    unsigned run;
    bool built, has_null;
    uint64_t *bits;    /* not NULL: of integers lo … lo + span, one each (else a hash table:) */
    int64_t lo;
    uint64_t span;
    size_t mask;       /* slots - 1 (a power of two) */
    int64_t *slots;    /* -1 = empty, else index into keys */
    Value *keys;       /* converted as the comparison converts them */
    size_t *odd, nodd; /* rows (a, b): those with a NULL, which are in no slot */
    struct Arena *room_a; /* what was allocated there for the sets before: bytes, for so many (inset.c in_set_room) */
    void *room[2];
    size_t nroom[2];
};

/* A subquery's values for all rows of a statement (byrow.h). */
struct Once {
    struct Arena *a;
    bool done;
    const Value *vals;
    size_t n;          /* as subquery_hook gives them */
    struct InCache in; /* x IN: the set of them (eval.c) */
};

typedef struct Expr Expr;

enum PureUse { PURE_CHECK = 1, PURE_GENERATED, PURE_INDEX };

struct Expr {
    ExprKind kind;
    OpKind op;
    uint32_t off;          /* source offset of the first token */
    uint32_t end;          /* source offset just past the last token */
    Value lit;             /* EX_LITERAL */
    Expr *a, *b, *c;       /* operands */
    bool negated;          /* NOT IN, NOT BETWEEN, NOT LIKE */
    bool factored;         /* EX_BINARY =: it stands in every side of an OR, and once more beside it (parse_expr.c) */
    bool glob;             /* EX_LIKE: GLOB instead of LIKE */
    int cast_aff;          /* EX_CAST: target Affinity */
    int agg;               /* EX_FUNC: 1 + aggregate slot, 0 if not one */
    int agg_out;           /* … an aggregate of the query so many levels out (aggouter.c; 0: its own) */
    const char *name;      /* column or function name (NUL-terminated) */
    const char *table;     /* qualifier, or NULL */
    Expr **args;           /* function arguments */
    int nargs;
    bool distinct;         /* f(DISTINCT x) */
    bool star_arg;         /* count(*) */
    bool agg_filter;       /* json_group_*(…) FILTER (WHERE c): c is the last argument; an EX_CASE: what other aggregates' argument x becomes, CASE WHEN c THEN x END */
    struct OrderTerm *agg_order; /* group_concat(x ORDER BY y, …) */
    int nagg_order;
    struct Select *sub;    /* EX_SUBQUERY, EX_EXISTS, EX_IN with a SELECT */
    int depth;             /* EX_COLUMN: 0 = own query, d = d queries out */
    int star, star_src;    /* EX_COLUMN from a * or a folded subquery (fold.c): 1 + the column's number (-1: the rowid) and its place in FROM (else 0) */
    int star_depth;        /* … of the query so many levels out */
    int star_out;          /* … where that one is so many out from the query that a subquery was folded into (0: that one itself) */
    const char *as;        /* it stands for this column of a folded subquery (its name in the result), else NULL */
    /* Row values (parser): on EX_ROWCMP, EX_IN, EX_BETWEEN and EX_CASE the
     * size of the row values compared (operands may then be EX_ROW, or row
     * subqueries); on EX_SUBQUERY the columns it must have, subcol the one
     * it gives (UPDATE … SET (a, b) = (SELECT …)), setrow for that error */
    const struct DimRef *dim; /* EX_LOOKUP */
    int rown;
    int subcol;
    bool setrow;
    int height;            /* parser: 1 + the tallest operand (parse_expr.c fin) */
    /* filled in by the executor's binding pass */
    int col;               /* EX_COLUMN: column index in the row, -1 = rowid */
    int aff;               /* EX_COLUMN: Affinity of the column */
    bool konst;            /* bound, and its value depends on no row */
    bool pow63;            /* EX_LITERAL from the integer token 9223372036854775808 (a minus makes INT64_MIN) */
    bool hexmin;           /* EX_LITERAL 0x8000000000000000 (a minus in front is an error, as SQLite) */
    bool asked;            /* EX_LITERAL: the value of a subquery (wherefix.c) */
    bool folded;           /* EX_LITERAL 0 that the parser made of x AND 0 */
    bool truefalse;        /* EX_LITERAL TRUE or FALSE (not a column number in ORDER/GROUP BY) */
    bool number;           /* EX_COLUMN, a copy of computed values (computed.h): each is a number or NULL */
    bool bound;            /* EX_LITERAL: a parameter's value (not a column number either) */
    bool json_own;         /* EX_FUNC that makes JSON: what reads its value knows that, or nothing else in the statement could tell JSON from a text (parser) */
    bool json_arg;         /* EX_COLUMN, a window function: its value goes into a function that takes a JSON text for JSON (parser) */
    bool of_row;           /* EX_LITERAL for a trigger's NEW.column or OLD.column, EX_LOOKUP for a column of a join: it has the column's collation (coll) */
    bool as_col;           /* not an EX_COLUMN: stands for a column of a view or subquery; compared, it brings a collation as columns do (EX_COLLATE's coll, else BINARY), not as COLLATE does (fold_as_column) */
    bool of_rowid;         /* … NEW.rowid: with a rowid's INTEGER affinity (the other columns have none, as in SQLite) */
    bool of_total;         /* sum(), a part of a total() (fold_union.c): no error if it is too large for an integer */
    bool clock;            /* EX_FUNC: CURRENT_DATE, _TIME, _TIMESTAMP (not date() …) */
    unsigned char pure;    /* EX_FUNC in a text that must always say the same (PureUse): 'now' is an error */
    int coll;              /* Collation: EX_COLLATE's; EX_COLUMN's column's and a comparison's (bind);
                            * other nodes: SQLite's collation of the expression (bind) */
    bool has_coll;         /* an explicit COLLATE in the tree (SQLite's EP_Collate; bind) */
    unsigned char coll_lo, coll_hi; /* EX_BETWEEN: those of its two comparisons (coll: 0 if both are) */
    const struct FuncDef *fdef; /* EX_FUNC (scalar): the function */
    /* EX_FUNC with constant arguments: points at cache_store, so that the
     * first call's result is reused for every row of the statement (the
     * value lives in the statement arena, like the tree). */
    struct ExprCache *cache;
    int64_t digits_of;     /* EX_LITERAL, an integer that is compared with a column of texts: this one … */
    char digits[24];       /* … as a text of ndigits bytes (bind) */
    unsigned char ndigits;
    struct ExprCache { bool done; Value v; } cache_store;
    /* EX_FUNC with OVER (row_number, rank, dense_rank): the window, and
     * 1 + its slot in EvalCtx.win_vals (set by the executor) */
    struct WindowSpec *win;
    int win_slot;
    bool win_named;        /* … ORDER BY names the result that it is in */
    /* EX_FTS_AUX: FTS_FN_*; fts_slot = the source's MATCH (Source.match,
     * set when that MATCH binds; NULL there = no MATCH); col = where the
     * source's columns start in the row; args[1..] = bm25 weights or
     * highlight's column, open and close texts */
    int fts_fn;
    struct FtsMatchCache **fts_slot;
    const double *fts_w;   /* rank: its weight per column, or NULL (all 1) */
    bool fts_join;         /* the row is a join's, which may have none of this table */
    const struct Table *fts_table;
    /* EX_IN (allocated by the parser): a hash set of the values of the
     * subquery (or constant list), built in the statement arena the second
     * time the same values are tested (inset.h) */
    struct InCache *in;
    /* EX_MATCH: points at fts_store once bound (fts_match.c) */
    struct FtsMatchCache *fts;
    struct FtsMatchCache {
        const struct Table *t; /* the fts5 table */
        uint32_t off;          /* error position */
        int only_col;          /* col MATCH q: that column only; -1 = all */
        bool joined;           /* rows are a join's: copies, with the rowid behind them */
        struct FqNode *q;      /* parsed query (statement arena) for qtext */
        /* an earlier MATCH on the same table in this query: SQLite ANDs
         * them, so bm25/rank/highlight use comb = AND(its query, q) */
        struct FtsMatchCache *and_prev;
        struct FtsComb *comb; /* fts_match.c, statement arena */
        struct FqNode *qcol;  /* q with only_col baked into its phrases (for comb) */
        const struct FqNode *qcol_src;
        const char *qtext;
        uint32_t qlen;
        /* per-row token scratch, grown geometrically in the statement
         * arena (so rows do not each allocate) */
        char *buf;
        size_t buf_cap, buf_len;
        size_t *toff, *tlen;
        size_t tok_cap, ntok;
        struct ColToks *cols;
        /* bm25 (fts_match.c): the query's phrases in order, rows that
         * contain each (IDF), for query st_q at table version st_ver */
        const struct FqNode *st_q;
        uint64_t st_ver;
        size_t st_rows;
        int nphr;
        struct FqRef *phr;
        double *idf, *freq, avgdl;
        /* a query that is one phrase: the rows holding it (ascending), as
         * bm25_stats found them, for query hit_q (else hit_q is NULL) */
        const struct FqNode *hit_q;
        const uint32_t *hit_rows;
        size_t nhit_rows;
        const uint16_t *hit_tf; /* how often it occurs in each (pair index), or NULL */
        /* rows tested one by one with query bits_q, and after some of them a
         * bit per slot of the index bits_ix says which match (else NULL) */
        const struct FqNode *bits_q;
        uint64_t *bits, bits_ix;
        size_t tested;
        /* … and their ranks with the weights rank_w (NULL: all 1), a value per
         * slot (NaN: none), after so many (asked) were worked out one by one */
        const struct FqNode *rank_q;
        uint64_t rank_ix;
        size_t asked;
        const double *rank_w;
        double *ranks;
    } fts_store;
};

/* Window frames (lang_windowfunctions.html): the kind, and each bound. */
enum { FR_NONE = 0, FR_ROWS, FR_RANGE, FR_GROUPS };
enum { FB_UNBOUNDED_PRECEDING = 0, FB_PRECEDING, FB_CURRENT, FB_FOLLOWING, FB_UNBOUNDED_FOLLOWING };
enum { FX_NO_OTHERS = 0, FX_CURRENT_ROW, FX_GROUP, FX_TIES };

typedef struct WindowSpec {
    Expr **part;           /* PARTITION BY */
    int npart;
    struct OrderTerm *order;
    int norder;
    const char *ref;       /* OVER name: a WINDOW clause entry, copied in at bind */
    uint32_t ref_off;
    const char *base;      /* (name …): the entry this one starts from; added at bind, then based */
    uint32_t base_off;
    bool based;
    /* frame of aggregate window functions; FR_NONE = SQLite's default
     * (RANGE BETWEEN UNBOUNDED PRECEDING AND CURRENT ROW) */
    int frame, fstart, fend, exclude;
    Expr *fstart_n, *fend_n; /* n PRECEDING / FOLLOWING */
    uint32_t frame_off;
} WindowSpec;

typedef struct ResultCol {
    Expr *e;
    const char *alias;     /* NULL if none */
    const char *text;      /* source text of the expression, for naming */
} ResultCol;

typedef struct OrderTerm {
    Expr *e;
    bool desc;
    int nulls;             /* 0 default, 1 NULLS FIRST, 2 NULLS LAST */
} OrderTerm;

typedef enum { JOIN_INNER = 0, JOIN_LEFT, JOIN_CROSS, JOIN_RIGHT, JOIN_FULL } JoinKind;

/* One table in FROM, and how it joins to the items before it. */
typedef struct FromItem {
    const char *name;      /* table or table-function name */
    uint32_t off;
    char schema;           /* written main.name ('m') / temp.name ('t'), else 0 */
    const double *rank_w;  /* fts5: what `rank` weighs the columns with in this query (fts_rank_terms), or NULL */
    bool stored;           /* read by a stored view or trigger: no TEMP table is meant (temp.h) */
    const char *alias;     /* NULL if none */
    bool is_func;          /* name(args): a table-valued function */
    const char *indexed_by; /* INDEXED BY name (checked to exist), "" for NOT INDEXED, or NULL */
    uint32_t indexed_by_off;
    bool lateral;          /* … whose args read earlier FROM items (bound to them; run per row) */
    Expr **args;
    int nargs;
    JoinKind join;         /* first item: JOIN_INNER */
    bool comma;            /* `, item` (JOIN_CROSS, but reorderable: only CROSS JOIN fixes the order) */
    struct Select *sub;    /* FROM (SELECT …) [AS alias] */
    const struct Cte *names; /* … that stands for a view or WITH table which names its columns (fold.c): only name, cols, ncols */
    Expr *on;              /* ON condition or NULL */
    bool natural;          /* NATURAL JOIN: USING every common column */
    const char **using_cols; /* JOIN … USING (cols) */
    uint32_t *using_offs;
    int nusing;
    struct Flat *flat;     /* a subquery, WITH table or view folded into this query (fold.c): what it shows; its tables are this item … */
    bool part;             /* … and those after it with this set (no name reaches them) */
    bool real;             /* name is a stored table's, whatever WITH has */
    bool own_tried;        /* it names a WITH table read elsewhere, too: cteown.c has looked whether it should read a copy of its own */
    bool leads;            /* its loop is the outermost: a recursion's step over many rows at once (cte.c) */
    struct Cte *recurs;    /* a recursion that depends on the row of the query around: filled again for each run (select.c) */
    struct Table *past;    /* a function run again for each row of other items: the rows it had (scan.c lateral_run) */
    struct Table *kept;    /* what it reads is stored once for every run of the query: a view's, WITH table's or subquery's rows that depend on none (sources.c open_item) */
    bool *used;            /* per column of the table: named somewhere in the query (set by binding; Source.used) */
} FromItem;

typedef enum { CO_UNION, CO_UNION_ALL, CO_INTERSECT, CO_EXCEPT } CompoundOp;

struct Select;

/* WITH name [(cols)] AS (select) */
typedef struct Cte {
    const char *name;
    const char **cols;     /* NULL = the select's result names */
    int ncols;
    struct Select *sel;
    bool stored;           /* AS MATERIALIZED: not folded into the query (fold.c) */
    int reads;             /* how often the statement has its name in a FROM, at most (0: not counted) */
    /* set while running (ctes_push) */
    const struct EvalCtx *outer; /* what the select sees besides its own FROM: the query around the one with the WITH */
    size_t scope;          /* and the WITH tables in sight there (Db.ctes) */
    struct Table *table;   /* materialized result */
    struct Table *working; /* recursive step: rows of the last round */
    int *affs;             /* a recursive one: its columns' affinities (-1: none), once known */
    bool busy;             /* being materialized */
} Cte;

/* Result columns of a bracketed join (Select.nested): NEST_SEEN are its *,
 * NEST_NAMED only `table.column` reaches (merged by USING), NEST_ROWID are
 * its tables' rowids. */
enum { NEST_SEEN, NEST_NAMED, NEST_ROWID };

typedef struct Select {
    uint32_t off;          /* a core: source offset of its SELECT or VALUES */
    ResultCol *cols;
    int ncols;
    const ResultCol *shown; /* while it runs: these, with every * written out, bound (NULL: not yet; ready.c); a view's columns may have subqueries */
    int nshown;
    bool distinct;
    OrderTerm *order;
    int norder;
    bool order_idle;       /* a subquery whose ORDER BY decides nothing, as what reads it sorts its rows or joins them: dropped once its names are known */
    int idle_terms;        /* … a compound's, while it runs without: so many */
    FromItem *from;        /* FROM list (joins in order), nfrom == 0: none */
    int nfrom;
    Expr *where;
    const Expr *where_was, *where_now; /* … before wherefix.c changed it to where_now (NULL: it did not): SQLite reads small tables by that */
    Expr **group;
    int ngroup;
    Expr *having;
    const char **win_names; /* WINDOW name AS (…), … */
    WindowSpec **win_specs;
    int nwin;
    Expr *limit;
    Expr *offset;
    /* compound: a wrapper Select holds only ORDER BY/LIMIT and points to
     * the first core; cores are chained by next (left-associative) */
    Expr ***values;        /* VALUES core: rows of expressions */
    int nvalues;
    int values_len;
    Cte *ctes;             /* WITH … in front of this select */
    int nctes;
    struct Select *compound;
    struct Select *next;
    CompoundOp next_op;    /* operator between this core and next */
    bool core;             /* it is one of these cores */
    bool own_sort;         /* the wrapper's ORDER BY is that of the query around it, which SQLite does not merge with it */
    int height;            /* parser: tallest expression inside, nested queries included */
    bool nested;           /* a bracketed join in FROM: SELECT * whose columns keep their tables' names */
    bool brackets;         /* … as written (else the parser's: what comes before a RIGHT / FULL JOIN's end) */
    /* set while running */
    bool correlated;       /* refers to columns of an enclosing query */
    short expected;        /* stored for a FROM item: Table.expected of its result (joincost.c) */
    bool one_row;          /* a scalar subquery (or a row's): its first row is all that is read (SQLite plans it with LIMIT 1) */
    bool fold_tried;       /* fold_from has seen it */
    bool never, never_tried; /* it gives no rows, whatever FROM has; norows.c has looked */
    short outermost;       /* 1 + the FROM item that was the outermost loop when it ran last */
    bool costly_last;      /* WHERE's terms with subqueries stand last (costly_last) */
    bool exists_tried;     /* existsin.c has seen its WHERE */
    bool by_row;           /* every term of WHERE reads a row (narrow.c fixed_terms_hold) */
    /* correlated: the enclosing queries' columns it reads (as the next one out sees them), for the results kept by them (memo.c) */
    struct Expr **outer;
    int nouter;
    bool no_memo;          /* its result depends on more: random(), a WITH table that is correlated, too many columns */
    struct Memo *memo;
    struct ColSet *colset; /* the values of its one column, as bits (colset.h): the same for all of the statement */
    bool agg_barred;       /* where its subqueries bind now (WHERE, ON), no aggregate of this query may stand */
    bool outer_aggs;       /* its subqueries hold aggregates of this query (aggouter.c) … */
    signed char sub_aggs;  /* … or may: 1 (0: not looked yet, -1: no) */
    bool subs;             /* its expressions have subqueries in them (set when they bind) */
    bool partner;          /* made by push.c: the values that an equality leaves for a column (the same values wherever a copy of it stands) */
    bool strict;           /* conditions go into it only on columns that compare alike in all cores, whatever SQLite does (cteown.c) */
    bool pushed;           /* push_into has told it what the query reading it wants: conditions, a LIMIT, and */
    const Expr *rn;        /* only rows whose result rn, a row_number() or rank(), is … */
    int64_t rn_most;       /* … at most this (0: all); */
    int64_t rn_lead;       /* … of these the first so many (0: all) in the order `lead` of one of its results */
    struct OrderTerm *lead;
    int lead_col;          /* … this one, from 1 */
    bool no_ties;          /* its LIMIT is a guess (guess.h): none of the rows that may equal one left out, by its ORDER BY */
    bool *rn_cut;          /* set: there were others */
    bool capped;           /* it runs under a guessed cap on the distance it sorts by (nearcap.h) */
    bool of_end;           /* asks for min()'s or max()'s row (endrow.c): SQLite's plan takes the values of a list as in their order */
    bool walked;           /* its rows came in the order of its ORDER BY, not by a sort (endrow.c) */
    bool best_only;        /* its groups are worth it only if a search finds the best (groupbest.c): no table is read whole for them */
    struct Select *guess;  /* the subquery in FROM (item guess_item) that gives fewer rows than this query may need (guess.h); */
    int guess_item;
    bool guessed;          /* … did so, and it was too few */
    unsigned char near_skip;  /* correlated: so many runs go without a look at the nearest rows first … */
    unsigned char near_skips; /* … and so many did after the last one where that was no help (jointopk.c) */
    const struct Expr *res0; /* first result column as last run (bound;
                              its affinity is a scalar subquery's), or NULL */
    const char **nest_from; /* nested: per result column its table's name in the join (NULL: none) */
    unsigned char *nest_kind; /* … and NEST_* */
    const struct Expr *const *res; /* all result columns as last run (row subqueries), or NULL */
    int nres;
    short loops_out;       /* 1 + about how often what surrounds it goes round, as SQLite counts (joincost.c; 0: not asked yet) */
    bool in_line;          /* … it was asked whether its one table's rows are to come in another order (access_in_line) */
    struct JoinPlan *plan; /* the loops over FROM as first planned (joincost.c), or NULL */
    bool ran;              /* run (so bound) at least once in this statement, or
                              checked by a dry run (select.c check_unrun) */
    bool cached;           /* uncorrelated subquery: result kept below */
    Value *cache;          /* first-column values */
    size_t ncache;
    struct ListedSet *listed; /* … as a list that column copies are tested with (coltree_make.c), or NULL */
    /* EXISTS correlated only through `inner = outer` (select.c
     * exists_by_set): 0 not tried, 1 answered by xset (the inner column's
     * values of the rows that pass the rest of WHERE; NULL: by the inner
     * column's index), -1 not so */
    signed char xstate;
    bool xmany;            /* … too many lookups in an index: the values are to be hashed */
    size_t xlooked;        /* … lookups so far */
    const int *order_ref;  /* per ORDER BY term the result column it names (-1: an expression of its own); once known, */
    const OrderTerm *ref_order; /* … for these terms (a copy of the query may have others) */
    bool no_join_groups;   /* joingroups.c: tried, and its states could not be added */
    bool no_star;          /* starjoin.c: it runs for each row of another query, and its loops find few rows soon */
    bool any_order;     /* its rows are a set to whoever runs it */
    unsigned char as_set; /* … and one of several equal ones will do (IN); 2: … and is better (they are sorted: a UNION's core) */
    const bool *unread; /* … it reads none of these results, of nunread (unread.h; NULL: not known) */
    int nunread;
    bool no_values;     /* … and asks only whether there is one (EXISTS) */
    int64_t xspent, xlong; /* … nanoseconds spent on running it per row before that is decided, but
                              for the longest run (it may have built an index) */
    int64_t xagain;        /* … running it for all at once took too long: not again before that much is spent */
    struct InCache *xset;
    const struct Expr *xouter, *xinner; /* (xouter: a column one level up) */
    int xcoll;
    struct SubLookup *lookup;  /* … by an index, without a run (sublookup.c) */
    struct ColdHold *hold;     /* … its rows for all of these at once, from the file (coldhold.h) */
    struct SubGroups *per_key; /* a scalar subquery: its results for all keys at once (subgroups.c) */
    struct SubRanges *ranges; /* … also by bounds, or an EXISTS: the rows that answer it, sorted (subranges.c) */
    struct Once *once;         /* a statement's rows run one by one, each a copy of this: its values are kept there (byrow.h) */
    Value *out;            /* IN (SELECT …) that is correlated: the values of its last run (room for out_cap) */
    size_t out_cap;
    unsigned out_run;      /* (which run) */
    bool of_star;          /* a join as a query on its large table (starjoin.c): */
    const struct GroupOrder *star_groups; /* … the order its groups have as the join is planned (Scan.groups) */
    struct Select *reader; /* a subquery in FROM: the query that runs it, once for each run of its own (NULL: not known) */
    bool part_again;       /* a core of a correlated compound: it may be ready, too, whether it is correlated or not */
    Expr **again;          /* per result column with an alias and a subquery in it: as subqueries that call it by that take it (bind.c outer_alias) */
    bool kept;             /* of a view's text: off is a place in that */
    bool step;             /* reads the recursive WITH table that it is a part of */
    struct ReadySelect *ready; /* a correlated one: bound, for its next runs (select.c run_again); NULL: not */
} Select;

/* What term i of q's ORDER BY sorts by: the result column that it names, if
 * that is known by now, else its own expression. */
static inline const Expr *order_term(const Select *q, int i) {
    const int c = q->order_ref && q->ref_order == q->order ? q->order_ref[i] : -1;
    return c >= 0 && q->res && c < q->nres ? q->res[c] : q->order[i].e;
}

typedef struct ColumnDef {
    const char *name;
    uint32_t off;
    const char *type;      /* declared type text, "" if none */
    bool not_null;
    unsigned char nn_conflict; /* NOT NULL ON CONFLICT … (OnConflict) */
    const char *default_sql; /* DEFAULT expression source text, NULL = none */
    const char *gen_sql;     /* GENERATED ALWAYS AS (expr): expr text, NULL = none */
    uint32_t gen_off;
    uint32_t gen_expr_off;   /* where gen_sql starts in the statement */
    bool gen_stored;         /* STORED (VIRTUAL columns are stored too) */
    bool autoinc;            /* PRIMARY KEY AUTOINCREMENT */
    int coll;                /* COLLATE (Collation) */
    uint32_t end;            /* where the ',' or ')' after it stands */
} ColumnDef;

/* PRIMARY KEY or UNIQUE over named columns (column or table constraint). */
typedef struct KeyDef {
    const char **cols;
    uint32_t *offs;
    int *colls;              /* per column: an explicit COLLATE (Collation) or -1; NULL: none */
    bool *descs;             /* per column: written DESC; NULL: none */
    int n;
    bool primary;
    bool desc;               /* a column's PRIMARY KEY DESC: no rowid alias, even on an INTEGER */
    unsigned char conflict;  /* ON CONFLICT … (OnConflict) */
} KeyDef;

/* What ON DELETE and ON UPDATE do. */
typedef enum FkAction { FK_NO_ACTION, FK_RESTRICT, FK_SET_NULL, FK_SET_DEFAULT, FK_CASCADE } FkAction;

/* FOREIGN KEY (cols) REFERENCES parent (to), or a column's REFERENCES. */
typedef struct FkDef {
    const char **cols;
    uint32_t *offs;
    int n;
    const char *parent;
    uint32_t parent_off;
    const char **to;         /* NULL: the parent's PRIMARY KEY */
    uint32_t *to_offs;
    int nto;
    unsigned char on_delete, on_update; /* FkAction */
    bool deferred;           /* DEFERRABLE INITIALLY DEFERRED */
    bool of_column;          /* written at its column */
} FkDef;

/* Where a constraint of CREATE TABLE stands, its CONSTRAINT name included. */
typedef enum ConsKind { CK_NAME, CK_NOT_NULL, CK_NULL, CK_CHECK, CK_KEY, CK_REFERENCES } ConsKind; /* CK_NAME: CONSTRAINT x alone */
typedef struct ConsSpan {
    uint32_t from, to;
    const char *name;        /* NULL: none */
    int col;                 /* the column (its number) it was written at; -1: none */
    ConsKind kind;
} ConsSpan;

typedef struct CreateTable {
    const char *name;
    uint32_t name_off;
    bool temp;             /* CREATE TEMP TABLE / temp.name: never written to the file */
    char schema;           /* as FromItem.schema */
    bool strict;           /* … ) STRICT: column types enforced */
    uint32_t norowid;      /* … ) WITHOUT ROWID: 1 + where that stands */
    bool if_not_exists;
    ColumnDef *cols;
    int ncols;
    KeyDef *keys;
    int nkeys;
    const char **checks;   /* CHECK expression source texts */
    uint32_t *check_offs;  /* where each starts in the statement */
    int *check_cols;       /* the column (its number) each was written at; -1: none */
    int nchecks;
    FkDef *fks;
    int nfks;
    ConsSpan *spans;       /* the constraints in the order they are written in */
    int nspans;
    uint32_t cons_at;      /* the ',' before the first table constraint, else as close_at */
    uint32_t close_at;     /* the ')' after columns and constraints */
    uint32_t end;          /* of the text that sqlite_schema shows (from name_off) */
    /* CREATE VIRTUAL TABLE name USING module(args): module != NULL, the
     * arguments as raw source texts (split at top-level commas), and the
     * text SQLite stores: "CREATE VIRTUAL TABLE " + source from the name. */
    const char *module;
    uint32_t module_off;
    const char **vargs;
    uint32_t *varg_offs;
    int nvargs;
    const char *vsql;
    uint32_t vsql_name_len; /* bytes of the name as written in vsql */
    /* CREATE TABLE name AS query: columns and rows from the query */
    struct Select *as_query;
} CreateTable;

/* ALTER TABLE table ADD [COLUMN] coldef | RENAME TO new_name
 * | RENAME [COLUMN] column TO new_name | DROP [COLUMN] column
 * | ADD [CONSTRAINT name] CHECK (…) | DROP CONSTRAINT name
 * | ALTER [COLUMN] column (SET | DROP) NOT NULL */
typedef enum AlterCons { AC_NONE, AC_ADD_CHECK, AC_DROP, AC_SET_NOT_NULL, AC_DROP_NOT_NULL } AlterCons;
typedef struct AlterTable {
    const char *table;
    uint32_t table_off;
    char schema;           /* as FromItem.schema */
    bool rename;           /* RENAME TO, or RENAME COLUMN when column is set */
    bool drop_column;
    const char *column;    /* RENAME COLUMN / DROP COLUMN target */
    uint32_t column_off;
    const char *new_name;
    uint32_t new_name_off;
    bool new_quoted;       /* new_name stands in quotes */
    CreateTable *add;      /* ADD COLUMN: one column and its constraints */
    AlterCons cons;        /* a change of the constraints: */
    const char *cons_name; /* CONSTRAINT name; NULL: none */
    uint32_t cons_off;
    const char *check;     /* ADD CHECK: the expression's text, and where it starts */
    uint32_t check_off;
    uint32_t from, to;     /* what is added, as written (a column, a CHECK, NOT NULL …) */
} AlterTable;

typedef struct DropTable {
    const char *name;
    uint32_t name_off;
    char schema;           /* as FromItem.schema */
    bool if_exists;
} DropTable;

/* INSERT OR …: ROLLBACK and FAIL act as ABORT (one statement = one change). */
/* OR … of INSERT/UPDATE and ON CONFLICT of a constraint
 * (lang_conflict.html): ABORT undoes the statement, FAIL keeps the rows
 * done before the failing one, ROLLBACK also ends an open transaction
 * (rolled back); IGNORE skips, REPLACE deletes. NONE = not written: the
 * constraint's own action counts, then ABORT. (Values are stored in
 * files: catrec.c.) */
typedef enum { OC_NONE = 0, OC_ABORT, OC_IGNORE, OC_REPLACE, OC_FAIL, OC_ROLLBACK } OnConflict;

/* INSERT … ON CONFLICT [(target) [WHERE …]] DO NOTHING | DO UPDATE SET
 * cols = exprs [WHERE where] (lang_upsert.html). */
typedef struct Upsert {
    const char *alias;     /* INSERT INTO t AS alias, or NULL */
    const char **target;   /* NULL = any uniqueness constraint */
    uint32_t *target_offs;
    int ntarget;
    uint32_t off;
    bool do_update;
    const char **cols;
    uint32_t *col_offs;
    Expr **exprs;
    int n;
    Expr *where;
} Upsert;

typedef struct Insert {
    OnConflict conflict;
    bool batch;            /* the rows are INSERTs of their own (prep_bind_rows) */
    Upsert *ups;           /* ON CONFLICT clauses, tried in order */
    int nups;
    const char *table;
    uint32_t table_off;
    char schema;           /* as FromItem.schema */
    const char *alias;     /* INTO t AS alias, or NULL */
    const char **cols;     /* NULL = all columns in order */
    uint32_t *col_offs;
    int ncols;
    Expr ***rows;          /* rows[i][j]; NULL for a row in lits */
    Value **lits;          /* lits[i]: row i's values when all are plain literals (else NULL) */
    int nrows;
    int row_len;           /* values per row (checked equal for all rows) */
    struct Select *select; /* INSERT … SELECT (rows == NULL then) */
    uint32_t select_off;
} Insert;

/* UPDATE table SET cols[i] = exprs[i], … [WHERE where] */
typedef struct Update {
    int conflict;          /* OnConflict: UPDATE OR IGNORE / REPLACE */
    const char *table;
    uint32_t table_off;
    char schema;           /* as FromItem.schema */
    const char *alias;     /* UPDATE t AS alias, or NULL */
    const char *indexed_by; /* … INDEXED BY (checked to exist), "" (NOT INDEXED) or NULL */
    uint32_t indexed_by_off;
    const char **cols;
    uint32_t *col_offs;
    Expr **exprs;
    int n;
    Expr *where;
    struct Select *from;   /* UPDATE … FROM items (its from list and joins), or NULL */
    /* an upsert's (upsert_bulk.c): the rows by position, and each one's values for cols */
    size_t *at, nat;
    Value **to;
} Update;

/* DELETE FROM table [WHERE where] */
typedef struct Delete {
    const char *table;
    uint32_t table_off;
    char schema;           /* as FromItem.schema */
    const char *alias;     /* DELETE FROM t AS alias, or NULL */
    const char *indexed_by; /* … INDEXED BY (checked to exist), "" (NOT INDEXED) or NULL */
    uint32_t indexed_by_off;
    Expr *where;
    size_t *at, nat;       /* not NULL: the rows by position (fkey_act.c) */
} Delete;

typedef struct VecIndexDef {
    const char *name;
    uint32_t name_off;
    const char *table;
    uint32_t table_off;
    const char *column;
    uint32_t column_off;
    const char *metric;
    uint32_t metric_off;
    const char *method;    /* NULL = default */
    uint32_t method_off;
} VecIndexDef;

/* CREATE [UNIQUE] INDEX [IF NOT EXISTS] name ON table (cols) */
typedef struct IndexDef {
    const char *name;
    uint32_t name_off;
    char schema;           /* as FromItem.schema */
    const char *table;
    uint32_t table_off;
    bool unique;
    bool if_not_exists;
    KeyDef key;            /* plain columns [COLLATE c] (complex = false) */
    /* an index on expressions or with a WHERE (an XIndex): its items and
     * WHERE, and the statement's text */
    bool complex;
    Expr **exprs;
    bool *desc;            /* per item: DESC */
    int nexprs;
    Expr *where;
    const char *sql;
} IndexDef;

typedef struct DropIndex {
    const char *name;
    uint32_t name_off;
    char schema;           /* as FromItem.schema */
    bool if_exists;
} DropIndex;

typedef enum {
    ST_SELECT,
    ST_CREATE_VECTOR_INDEX,
    ST_CREATE_INDEX,
    ST_DROP_INDEX,
    ST_CREATE_TABLE,
    ST_DROP_TABLE,
    ST_ALTER_TABLE,
    ST_BEGIN,
    ST_COMMIT,
    ST_ROLLBACK,
    ST_INSERT,
    ST_UPDATE,
    ST_DELETE,
    ST_CREATE_BRANCH,
    ST_USE_BRANCH,
    ST_DROP_BRANCH,
    ST_PRAGMA,
    ST_SAVEPOINT,          /* SAVEPOINT name */
    ST_RELEASE,            /* RELEASE [SAVEPOINT] name */
    ST_ROLLBACK_TO,        /* ROLLBACK [TRANSACTION] TO [SAVEPOINT] name */
    ST_CREATE_VIEW,
    ST_DROP_VIEW,
    ST_CREATE_TRIGGER,
    ST_DROP_TRIGGER,
} StmtKind;

/* CREATE [TEMP] TRIGGER [IF NOT EXISTS] name [BEFORE | AFTER | INSTEAD OF]
 * DELETE | INSERT | UPDATE [OF cols] ON table [FOR EACH ROW] [WHEN when]
 * BEGIN statement; … END; DROP TRIGGER [IF EXISTS] name (trigger.h) */
typedef enum { TR_BEFORE = 0, TR_AFTER, TR_INSTEAD } TrigTime;
typedef struct TriggerDef {
    const char *name;
    uint32_t name_off;
    bool if_not_exists, if_exists, temp;
    TrigTime time;
    StmtKind event;        /* ST_INSERT, ST_UPDATE or ST_DELETE */
    const char **cols;     /* UPDATE OF */
    uint32_t *col_offs;
    int ncols;
    const char *table;
    uint32_t table_off;
    char schema, table_schema; /* of its name, and of the table's: as FromItem.schema */
    struct Expr *when;
    struct Stmt **body;
    int nbody;
    uint32_t end_off;      /* just past END */
} TriggerDef;

/* CREATE VIEW [IF NOT EXISTS] name [(cols)] AS select; DROP VIEW [IF EXISTS] name */
typedef struct ViewDef {
    const char *name;
    uint32_t name_off;
    bool if_not_exists, if_exists;
    const char **cols;
    uint32_t *col_offs;
    int ncols;
    struct Select *select;
    bool temp;             /* CREATE TEMP VIEW v, CREATE VIEW temp.v */
    char schema;           /* as FromItem.schema */
} ViewDef;

/* Values for the parameters of a statement (?, ?NNN, :name, @name,
 * $name): positional values (`?` and `?NNN` take vals[index − 1]; a
 * named parameter its own index), or named values (names without their
 * prefix). The parser substitutes them as literals (Expr.bound). */
typedef struct Params {
    const Value *vals;
    int n;
    const char *const *names; /* named: NULL = positional */
    const uint32_t *name_lens;
    bool all_null;            /* every parameter is NULL (checking a statement at prepare) */
    struct ParamSites *sites; /* prep.c: every parameter becomes PARAM_MARK + its index here */
} Params;

/* Where the parser put a statement's parameters. */
typedef struct ParamSite {
    Expr *e;
    int idx;
    const char *name; /* with its prefix; '?' ones are positional */
    uint32_t n;
} ParamSite;
typedef struct ParamSites {
    VEC(ParamSite) v;
} ParamSites;
#define PARAM_MARK 0x5E17A1B2C3D40000LL

/* PRAGMA [schema.]name [= value | (value)]: the value is a bare name
 * (kept as text, `is_name`) or a constant expression. */
typedef struct PragmaStmt {
    const char *name;
    uint32_t name_off;
    char schema;            /* as FromItem.schema: PRAGMA temp.table_info(t) */
    bool has_value;
    bool is_name;
    const char *name_value; /* is_name: the bare name */
    struct Expr *value;     /* otherwise: the expression */
    uint32_t value_off;
} PragmaStmt;

/* CREATE BRANCH name [FROM other] / USE BRANCH name / DROP BRANCH [IF EXISTS] name */
typedef struct BranchStmt {
    const char *name;
    uint32_t name_off;
    const char *from;      /* NULL = the current branch */
    uint32_t from_off;
    bool if_exists;
} BranchStmt;

typedef struct Stmt {
    StmtKind kind;
    uint32_t off;          /* offset of the first token */
    Select *select;
    CreateTable *create;
    DropTable *drop;
    AlterTable *alter;
    Insert *insert;
    struct Update *update;
    struct Delete *del;
    VecIndexDef *vindex;
    IndexDef *index;
    DropIndex *drop_index;
    BranchStmt *branch;
    PragmaStmt *pragma;
    int nparams;           /* parameters in the text (the largest index) */
    ViewDef *view;         /* ST_CREATE_VIEW, ST_DROP_VIEW */
    TriggerDef *trigger;   /* ST_CREATE_TRIGGER, ST_DROP_TRIGGER */
    ResultCol *ret;        /* RETURNING columns of INSERT/UPDATE/DELETE */
    int nret;
    const char *sp_name;   /* ST_SAVEPOINT, ST_RELEASE, ST_ROLLBACK_TO */
    uint32_t sp_off;
    Cte *ctes;             /* WITH … in front of INSERT/UPDATE/DELETE */
    int nctes;
    bool explain;          /* EXPLAIN [QUERY PLAN] in front */
} Stmt;

#endif
