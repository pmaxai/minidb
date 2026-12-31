/* Internal interface shared by the parser files: parser.c (statements),
 * parse_query.c, parse_dml.c, parse_ddl.c, parse_trigger.c; parse_expr.c
 * (expressions), parse_func.c (function calls, CASE, CAST), parse_tokens.c
 * (names, literals, types, errors). Not used outside the parser.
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
    int qdepth;     /* queries open inside each other (parse_query) */
    int qheight;    /* tallest expression so far in the query being parsed */
    /* parameters: their values (NULL: none given, a parameter is an
     * error), the largest index so far, and the named ones seen (index i
     * → pnames[i − 1], NULL for ?/?NNN) */
    const Params *params;
    int param_max;
    const char **pnames;
    uint32_t *pname_lens;
    int pnames_cap;
    /* the names read by a FROM and the WITH tables so far, for Cte.reads */
    struct NameRead {
        const char *name;
        struct NameRead *next;
    } *reads;
    struct WithList {
        struct Cte *ctes;
        int n;
        struct WithList *next;
    } *withs;
    int njson;          /* calls of json functions so far; */
    struct Expr *json;  /* … the last one that makes JSON, with */
    int json_inside;    /* … so many of them inside, itself too */
    bool in_trigger; /* RAISE() may stand here */
    bool kept;   /* the kept text of a view or trigger */
    bool stored; /* the kept text of a stored view or trigger: its tables are stored ones */
} Parser;

/* parser.c: the statement at p->tok, up to what follows it. */
Stmt *parse_one(Parser *p);
/* parse_trigger.c: after CREATE [TEMP] TRIGGER / after DROP TRIGGER. */
TriggerDef *parse_create_trigger(Parser *p, bool temp);
TriggerDef *parse_drop_trigger(Parser *p);

void parse_name_read(Parser *p, const char *name);

void advance(Parser *p);
bool failed(Parser *p);
/* SQLite keywords that are names only in quotes (parse_expr.c). */
bool is_reserved_word(const Token *t);
/* Keywords of joins: names, but not where a bare alias or a type may stand. */
bool is_join_word(const Token *t);
/* May t name something: a word that is no keyword, or anything in quotes? */
static inline bool is_name(const Token *t) {
    return t->kind == TK_QIDENT || (t->kind == TK_IDENT && !is_reserved_word(t));
}
/* As syntax_error, where a name was expected: a keyword is told to need quotes. */
void *name_error(Parser *p, const char *expected);
/* Sets a syntax_error ("expected X, found Y" hint); returns NULL. */
void *syntax_error(Parser *p, const char *expected);
/* Consume the current token if it is kw / op (inline: callers pass
 * literals, so tok_is_* fold their lengths). */
static inline bool accept_kw(Parser *p, const char *kw) {
    if (!tok_is_kw(&p->tok, kw)) return false;
    advance(p);
    return true;
}
static inline bool accept_op(Parser *p, const char *op) {
    if (!tok_is_op(&p->tok, op)) return false;
    advance(p);
    return true;
}
bool expect_op(Parser *p, const char *op);
Expr *new_expr(Parser *p, ExprKind k, uint32_t off);
/* "(" [PARTITION BY …] [ORDER BY …] ")" → spec (statement arena), NULL on error */
WindowSpec *parse_window_spec(Parser *p);
/* Name from an identifier token, quotes removed. */
const char *tok_name(Parser *p, const Token *t);
Value string_literal(Parser *p, const Token *t);
/* A VALUES term that is one plain literal (number, -number, 'text',
 * X'blob', NULL, TRUE, FALSE) followed by ',' or ')': its value, tokens
 * consumed. Otherwise false; the caller restores the parser (tokens
 * may have been consumed). Errors are left to parse_expr. */
bool parse_plain_literal(Parser *p, Value *out);
/* A VALUES row `( literal, … )` of plain literals (as parse_plain_literal
 * takes them) read straight from the text, p->tok its '(': at most cap
 * values into out, their count returned, the parser then at the token
 * after ')'. -1 (nothing consumed) when the row holds anything else,
 * comments included: the token path decides. */
int parse_literal_row(Parser *p, Value *out, int cap);
/* A parameter token (p->tok, TK_PARAM) → a literal of its value. */
Expr *parse_param(Parser *p);
/* Expression with operators binding at least as tight as min_prec. */
Expr *parse_expr(Parser *p, int min_prec);
/* Row values (parse_expr.c): the "row value misused" error (NULL), and the
 * size of operands compared with each other (see there). */
void *row_misused(Parser *p, uint32_t off);
int row_operands(Parser *p, Expr *const *xs, int n, uint32_t off);
Expr *row_implied_terms(Parser *p, Expr *w);
/* SELECT body after the SELECT keyword (parser.c). */
Select *parse_select(Parser *p);
/* SELECT …, VALUES … or WITH … SELECT, nothing consumed yet. */
Select *parse_query(Parser *p);
/* [schema.]table or function(args …), as in FROM without an alias. */
bool parse_in_source(Parser *p, FromItem *it);
/* Declared type text such as "VARCHAR(20)" or "" (in parse_expr.c). */
const char *parse_type_name(Parser *p);


/* parser.c: a table or column name (bare, quoted or a string). */
bool parse_name(Parser *p, const char **name, uint32_t *off, const char *what);
/* [schema.]name of a table, view or index (parser.c parse_qualified). */
typedef struct QualName {
    const char *name;
    uint32_t off;
    char schema;       /* 'm' main., 't' temp., else 0 */
    uint32_t qual_off; /* where "schema." starts (off when there is none) */
} QualName;
bool parse_qualified(Parser *p, QualName *q, const char *what, bool create);
/* IGNORE, REPLACE, ABORT, FAIL or ROLLBACK; OC_NONE with the error set. */
OnConflict parse_conflict_action(Parser *p);
/* parse_ddl.c: the schema statements, after their leading keywords. */
IndexDef *parse_index(Parser *p, bool unique, uint32_t start);
CreateTable *parse_create_table(Parser *p);
AlterTable *parse_alter(Parser *p);
DropTable *parse_drop_table(Parser *p);
CreateTable *parse_create_virtual(Parser *p);
VecIndexDef *parse_vector_index(Parser *p);

/* ---- shared by parser.c, parse_query.c and parse_dml.c ---- */
void count_reads(const Parser *p);
bool parse_indexed(Parser *p, const char **name, uint32_t *off);
bool parse_changed_alias(Parser *p, const char **alias);
bool parse_from(Parser *p, Select *s);
bool parse_result_cols(Parser *p, ResultCol **out, int *nout);
bool parse_with_list(Parser *p, Cte **out, int *nout);
Update *parse_update(Parser *p);
Delete *parse_delete(Parser *p);
Insert *parse_insert(Parser *p, bool replace);
bool parse_upserts(Parser *p, Insert *ins);

/* ---- shared by parse_expr.c, parse_func.c and parse_tokens.c ---- */
void too_deep(Parser *p);
Expr *fin(Parser *p, Expr *e);
bool blob_literal(Parser *p, const Token *t, Value *out);
Token no_separators(Parser *p, Token t);
bool integer_literal(const Token *t, Value *out);
Value float_literal(const Token *t);
bool is_two_pow63(const Token *t);
Expr *parse_function(Parser *p, const Token *name_tok);
Expr *parse_case(Parser *p);
Expr *parse_cast(Parser *p);

#endif
