/* Tokenizer: turns the text of one statement into tokens.
 *
 * Ownership: tokens point into the statement text (no copies); the text
 * must outlive the tokens. Keywords are not separate kinds: the parser
 * matches TK_IDENT tokens case-insensitively, so quoted names ("select")
 * are never keywords. */
#ifndef MINIDB_LEXER_H
#define MINIDB_LEXER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

typedef enum {
    TK_EOF = 0,
    TK_INTEGER,   /* 123, 0x1f */
    TK_FLOAT,     /* 1.5, .5, 1e3 */
    TK_STRING,    /* 'text' (quotes included in p/n) */
    TK_BLOB,      /* X'0aff' */
    TK_IDENT,     /* bare word, may be a keyword */
    TK_QIDENT,    /* "name", `name` or [name] */
    TK_OP,        /* punctuation and operators */
    TK_PARAM,     /* ? or :name (reserved for later) */
    TK_ERROR,     /* unterminated string, bad character, ... */
} TokKind;

typedef struct Token {
    TokKind kind;
    uint32_t off;   /* byte offset in the statement text */
    uint32_t n;     /* length in bytes */
    const char *p;
} Token;

typedef struct Lexer {
    const char *src;
    size_t len;
    size_t pos;
} Lexer;

void lexer_init(Lexer *lx, const char *src, size_t len);
Token lexer_next(Lexer *lx);

/* True if tok is a bare word equal to kw (ASCII case-insensitive; kw in
 * any case). Inline: the parser calls these with literals, so the
 * lengths fold at compile time. */
static inline bool tok_is_kw(const Token *t, const char *kw) {
    if (t->kind != TK_IDENT) return false;
    size_t n = strlen(kw);
    if (t->n != n) return false;
    for (size_t i = 0; i < n; i++) {
        unsigned char a = (unsigned char)t->p[i], b = (unsigned char)kw[i];
        if (a >= 'A' && a <= 'Z') a = (unsigned char)(a + 32);
        if (b >= 'A' && b <= 'Z') b = (unsigned char)(b + 32);
        if (a != b) return false;
    }
    return true;
}
/* True if tok is the operator op. */
static inline bool tok_is_op(const Token *t, const char *op) {
    if (t->kind != TK_OP) return false;
    size_t n = strlen(op);
    return t->n == n && memcmp(t->p, op, n) == 0;
}

#endif
