/* Internal interface shared by the parser files (parse_expr.c for
 * expressions, parser.c for statements). Not used outside the parser.
 *
 * Ownership: as in parser.h; everything is allocated in p->a. */
#ifndef MINIDB_PARSE_INT_H
#define MINIDB_PARSE_INT_H

#include "arena.h"
#include "ast.h"
#include "error.h"
#include "lexer.h"

typedef struct Parser {
    Arena *a;
    Lexer lx;
    Token tok;      /* current token */
    Token prev;     /* last consumed token */
    DbError *err;
    int depth;
} Parser;

void advance(Parser *p);
bool failed(Parser *p);
/* Sets a syntax_error ("expected X, found Y" hint); returns NULL. */
void *syntax_error(Parser *p, const char *expected);
bool accept_kw(Parser *p, const char *kw);
bool accept_op(Parser *p, const char *op);
bool expect_op(Parser *p, const char *op);
Expr *new_expr(Parser *p, ExprKind k, uint32_t off);
/* "(" [PARTITION BY …] [ORDER BY …] ")" → spec (statement arena), NULL on error */
WindowSpec *parse_window_spec(Parser *p);
/* Name from an identifier token, quotes removed. */
const char *tok_name(Parser *p, const Token *t);
Value string_literal(Parser *p, const Token *t);
/* Expression with operators binding at least as tight as min_prec. */
Expr *parse_expr(Parser *p, int min_prec);
/* SELECT body after the SELECT keyword (parser.c). */
Select *parse_select(Parser *p);
/* SELECT …, VALUES … or WITH … SELECT, nothing consumed yet. */
Select *parse_query(Parser *p);
/* Declared type text such as "VARCHAR(20)" or "" (in parse_expr.c). */
const char *parse_type_name(Parser *p);

#endif
