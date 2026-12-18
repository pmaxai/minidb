/* Syntax tree produced by the parser and read by planner and executor.
 *
 * Ownership: every node and every string in the tree lives in the
 * statement arena; nothing here is freed individually. */
#ifndef MINIDB_AST_H
#define MINIDB_AST_H

#include <stdbool.h>
#include <stdint.h>

#include "value.h"

typedef enum {
    EX_LITERAL,
    EX_COLUMN,     /* [table.]name */
    EX_UNARY,      /* op a */
    EX_BINARY,     /* a op b */
    EX_FUNC,       /* name(args) */
    EX_STAR,       /* * or table.* in a result list */
} ExprKind;

typedef enum {
    OP_NONE = 0,
    /* binary */
    OP_OR, OP_AND,
    OP_EQ, OP_NE, OP_IS, OP_ISNOT,
    OP_LT, OP_LE, OP_GT, OP_GE,
    OP_BITAND, OP_BITOR, OP_SHL, OP_SHR,
    OP_ADD, OP_SUB, OP_MUL, OP_DIV, OP_MOD,
    OP_CONCAT,
    /* unary */
    OP_NOT, OP_NEG, OP_POS, OP_BITNOT,
} OpKind;

typedef struct Expr Expr;

struct Expr {
    ExprKind kind;
    OpKind op;
    uint32_t off;          /* source offset of the first token */
    uint32_t end;          /* source offset just past the last token */
    Value lit;             /* EX_LITERAL */
    Expr *a, *b;           /* operands */
    const char *name;      /* column or function name (NUL-terminated) */
    const char *table;     /* qualifier, or NULL */
    Expr **args;           /* function arguments */
    int nargs;
    bool distinct;         /* f(DISTINCT x) */
    bool star_arg;         /* count(*) */
};

typedef struct ResultCol {
    Expr *e;
    const char *alias;     /* NULL if none */
    const char *text;      /* source text of the expression, for naming */
} ResultCol;

typedef struct Select {
    ResultCol *cols;
    int ncols;
} Select;

typedef enum {
    ST_SELECT,
} StmtKind;

typedef struct Stmt {
    StmtKind kind;
    Select *select;
} Stmt;

#endif
