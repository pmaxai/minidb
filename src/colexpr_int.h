/* The nodes of an expression over the column copies (colexpr.h): made in
 * colexpr.c, worked out a block of rows at a time in colexpr_run.c. */
#ifndef MINIDB_COLEXPR_INT_H
#define MINIDB_COLEXPR_INT_H

#include "colcache_int.h"
#include "colexpr.h"
#include "coltree.h"

typedef enum { EN_COL, EN_CONST, EN_NEG, EN_ABS, EN_ADD, EN_SUB, EN_MUL, EN_DIV, EN_MOD, EN_IF, EN_COND, EN_ELSE, EN_CHOOSE, EN_CMP, EN_AND, EN_OR, EN_NOT, EN_DIST, EN_CALL } NodeKind;

enum { COLS_MOST = 8 };

typedef struct ExprNode {
    NodeKind kind;
    int slot;             /* EN_COL: its place in ColExpr.cols */
    const ColTree *cond;  /* EN_IF, EN_COND */
    const Expr *w;        /* … as written, for rows it cannot decide; EN_CALL: the call, its arguments a, b, c */
    ColCache *cs[TREE_COLS];
    const struct ExprNode *a, *b, *c; /* (EN_CHOOSE: c, if a then b) */
    OpKind op;            /* EN_CMP */
    bool texts;           /* … texts compare byte by byte, too */
    int metric;           /* EN_DIST: 1: l2; of column slot */
    Value q;              /* … to this vector */
    bool whole;           /* … k and v are those of all rows, */
    bool given;           /* … and the caller's (colexpr_view_with) */
    uint8_t *k;           /* a block's values (all but EN_COL) */
    int64_t *v;
    uint8_t *near;        /* EN_COL, EN_DIST: those of the rows Run.at */
    int64_t *nearv;
} ExprNode;

#endif
