/* Expression evaluation: one Expr → one Value, following SQLite's rules
 * for NULL, numeric conversion, integer overflow and comparison.
 *
 * Ownership: results that need new bytes (text from ||, casts, ...) are
 * allocated in ctx->arena, the statement arena. */
#ifndef MINIDB_EVAL_H
#define MINIDB_EVAL_H

#include "arena.h"
#include "ast.h"
#include "error.h"
#include "value.h"

typedef struct EvalCtx EvalCtx;

/* Runs the subquery e->sub and returns the first-column values of at most
 * max rows (0 = all), valid until the statement ends. Set by the executor. */
typedef bool (*SubqueryFn)(EvalCtx *ctx, const Expr *e, size_t max, const Value **vals, size_t *n);

struct EvalCtx {
    Arena *arena;
    DbError *err;
    const Value *row;      /* current row for EX_COLUMN (bound by exec) */
    int64_t rowid;
    bool no_row;           /* … is one of NULLs (count(*) of no rows): its rowid is NULL, too */
    const Value *agg_vals; /* finished aggregates of the current group */
    /* subqueries (set by the executor; NULL in contexts without them) */
    SubqueryFn subquery;
    void *db;
    EvalCtx *parent;       /* the enclosing query's context */
    const void *scope;     /* this query's SourceList (for binding) */
    struct Select *sel;    /* this query */
    const Value *win_vals; /* window function values of the current row */
    Arena *keep;           /* where what the syntax tree keeps for the next rows (ExprCache, InCache) goes: set
                              (eval_borrow) while arena is one that is let go of before the statement ends */
};

/* ctx evaluates in a until eval_give_back. */
static inline Arena *eval_borrow(EvalCtx *ctx, Arena *a) {
    Arena *was = ctx->arena;
    if (!ctx->keep) ctx->keep = was;
    ctx->arena = a;
    return was;
}

/* Evaluates in the arena of what is kept; returns the one to set back. */
static inline Arena *eval_keeping(EvalCtx *ctx) {
    Arena *was = ctx->arena;
    if (ctx->keep) ctx->arena = ctx->keep;
    return was;
}

/* The arena of what the syntax tree keeps for later runs. */
static inline Arena *eval_kept(const EvalCtx *ctx) { return ctx->keep ? ctx->keep : ctx->arena; }

/* Returns false and sets ctx->err on error. */
bool eval_expr(EvalCtx *ctx, const Expr *e, Value *out);
/* Whether condition e is true (NULL counting as `null`), computing only
 * what decides it (evaltest.c); false and ctx->err on error. */
bool eval_test(EvalCtx *ctx, const Expr *e, bool null, bool *yes);
/* a op b of the expressions ea and eb: affinities and collation coll applied. */
Value compare_exprs(EvalCtx *ctx, OpKind op, const Expr *ea, Value a, const Expr *eb, Value b, int coll);
/* EX_LOOKUP (starjoin.c). */
bool dim_value(EvalCtx *ctx, const Expr *e, Value *out);
/* … without setting it: whoever needs the value will report the error. */
bool eval_quiet(EvalCtx *ctx, const Expr *e, Value *out);
/* The same value for every row of the query it stands in, as long as that
 * runs: a constant, an enclosing query's column, or made of these (narrow.c). */
bool expr_fixed(const Expr *e);
/* The collation an expression brings to ORDER BY, GROUP BY, DISTINCT and
 * min/max: an explicit COLLATE, else a bound column's, else BINARY. */
static inline int expr_collation(const Expr *e) {
    return e ? e->coll : 0; /* (set by bind for every node; 0 = BINARY) */
}
/* a LIKE pat [ESCAPE *escape], or a GLOB pat (off: of the escape, for its error). */
bool like_values(EvalCtx *ctx, Value a, Value pat, const Value *escape, bool glob, uint32_t off, Value *out);
/* The collation comparing bound l and r (SQLite's
 * sqlite3BinaryCompareCollSeq; bind.c). */
int compare_collation(const Expr *l, const Expr *r);
/* SQLite's sqlite3ExprCollSeq of a bound expression: an explicit COLLATE,
 * else a column's (through CAST and unary +), else -1 (none). */
int expr_own_collation(const Expr *e);
/* SQLite's affinity of an expression (sqlite3ExprAffinity): a column's,
 * CAST's target, COLLATE's operand's, a scalar subquery's first column's
 * once it ran; -1: none. */
int expr_affinity_of(const Expr *e);
/* e, a comparison, bound: an integer in it that every row's text is compared
 * with is written as one once (Expr.digits). */
void compare_digits(Expr *e);
/* A hash of v, a value of either side of left = right: sides that compare
 * equal (after the comparison's conversions, under coll) have the same
 * hash. False for NULL, which equals nothing. */
bool equal_hash(EvalCtx *ctx, const Expr *left, const Expr *right, Value v, int coll, uint64_t *h);
/* x IN (VALUES …) / a compound subquery: its values (n rows of x's size)
 * take the IN's affinity, as SQLite stores them (select.c, when made). */
void in_values_affinity(EvalCtx *ctx, const Expr *e, Value *vals, size_t n);
/* The collation of `x IN (SELECT y …)` once the subquery ran: as for
 * x = y (explicit x, explicit y, x's column, y's column). */
int in_select_coll(const Expr *e);
/* x IN (SELECT col FROM t) by a lookup in t's index on col (subquery.c):
 * false if it is not that, or an error is set. */
bool in_by_index(EvalCtx *ctx, const Expr *e, Value x, Value *out);
/* … and is it to answer it for that many rows? */
bool in_wants_index(EvalCtx *ctx, const Expr *e, size_t rows);
/* A hash set of n values for tests `left = col` (col's values; affinity
 * and collation coll as that comparison has them), in ctx's arena;
 * in_set_has: whether a (not NULL) equals one of them. */
struct InCache *in_set_new(EvalCtx *ctx, const Expr *left, const Expr *col, const Value *vals, size_t n, int coll);
bool in_set_has(EvalCtx *ctx, const struct InCache *c, const Expr *left, const Expr *col, Value a, int coll);

/* Binary/unary operators on values (shared with the executor). */
Value op_binary(EvalCtx *ctx, OpKind op, Value a, Value b);
/* Sets the too_complex error of a text or blob past MAX_TEXT_BYTES at
 * off; returns false. */
bool text_too_big(EvalCtx *ctx, uint32_t off);
Value op_unary(OpKind op, Value a);

#endif
