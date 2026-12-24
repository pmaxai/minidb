/* Parser: statement text → syntax tree (ast.h).
 *
 * Ownership: the tree is allocated in the given arena; the text must
 * outlive it (names are copied, but literals may point into the text). */
#ifndef MINIDB_PARSER_H
#define MINIDB_PARSER_H

#include "arena.h"
#include "ast.h"
#include "error.h"

/* Maximum nesting of expressions before `too_complex`. */
#define PARSER_MAX_DEPTH 1000
/* Queries nested in queries (FROM / IN / scalar subqueries, CTE bodies):
 * every level costs several parser and executor frames (SQLite's own
 * parser stops at about 100). */
#define PARSER_MAX_QUERY_DEPTH 200

/* Parses exactly one statement (a trailing ';' is allowed).
 * Returns NULL and sets err on failure, or NULL without error if the
 * text holds no statement at all (only spaces/comments). */
Stmt *parse_statement(Arena *a, const char *src, size_t len, DbError *err);
/* The same with values for its parameters (NULL: none; a parameter in
 * the text is then an error, wrong_argument_count). Positional values
 * must match the number of parameters. */
Stmt *parse_statement_params(Arena *a, const char *src, size_t len, const Params *params, DbError *err);

/* The kept text of a view or trigger. One that is not TEMP itself names no
 * TEMP tables (FromItem.stored; the schema of what a trigger changes). */
Stmt *parse_kept(Arena *a, const char *text, bool temp, DbError *err);

/* Parses one whole expression (stored DEFAULT and CHECK texts). */
Expr *parse_expression(Arena *a, const char *src, size_t len, DbError *err);

#endif
