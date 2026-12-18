#include "lexer.h"
#include "util.h"

#include <string.h>

void lexer_init(Lexer *lx, const char *src, size_t len) {
    lx->src = src;
    lx->len = len;
    lx->pos = 0;
}

static bool is_ident_start(unsigned char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c >= 0x80;
}

static bool is_ident_char(unsigned char c) {
    return is_ident_start(c) || (c >= '0' && c <= '9') || c == '$';
}

static bool is_digit(unsigned char c) { return c >= '0' && c <= '9'; }

static void skip_space_and_comments(Lexer *lx) {
    const char *s = lx->src;
    while (lx->pos < lx->len) {
        unsigned char c = (unsigned char)s[lx->pos];
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v') {
            lx->pos++;
        } else if (c == '-' && lx->pos + 1 < lx->len && s[lx->pos + 1] == '-') {
            while (lx->pos < lx->len && s[lx->pos] != '\n') lx->pos++;
        } else if (c == '/' && lx->pos + 1 < lx->len && s[lx->pos + 1] == '*') {
            lx->pos += 2;
            while (lx->pos < lx->len &&
                   !(s[lx->pos] == '*' && lx->pos + 1 < lx->len && s[lx->pos + 1] == '/')) {
                lx->pos++;
            }
            lx->pos = lx->pos + 2 <= lx->len ? lx->pos + 2 : lx->len;
        } else {
            break;
        }
    }
}

static Token make(Lexer *lx, TokKind k, size_t start) {
    Token t = {k, (uint32_t)start, (uint32_t)(lx->pos - start), lx->src + start};
    return t;
}

/* Quoted text with doubled quote as escape. */
static Token quoted(Lexer *lx, char close, TokKind kind, size_t start) {
    lx->pos++;
    while (lx->pos < lx->len) {
        if (lx->src[lx->pos] == close) {
            if (close != ']' && lx->pos + 1 < lx->len && lx->src[lx->pos + 1] == close) {
                lx->pos += 2;
                continue;
            }
            lx->pos++;
            return make(lx, kind, start);
        }
        lx->pos++;
    }
    return make(lx, TK_ERROR, start);
}

static Token number(Lexer *lx, size_t start) {
    const char *s = lx->src;
    size_t n = lx->len;
    if (s[lx->pos] == '0' && lx->pos + 1 < n && (s[lx->pos + 1] == 'x' || s[lx->pos + 1] == 'X')) {
        lx->pos += 2;
        size_t h = lx->pos;
        while (lx->pos < n && strchr("0123456789abcdefABCDEF", s[lx->pos]) && s[lx->pos]) lx->pos++;
        if (lx->pos == h || (lx->pos < n && is_ident_char((unsigned char)s[lx->pos]))) {
            while (lx->pos < n && is_ident_char((unsigned char)s[lx->pos])) lx->pos++;
            return make(lx, TK_ERROR, start);
        }
        return make(lx, TK_INTEGER, start);
    }
    TokKind k = TK_INTEGER;
    while (lx->pos < n && is_digit((unsigned char)s[lx->pos])) lx->pos++;
    if (lx->pos < n && s[lx->pos] == '.') {
        k = TK_FLOAT;
        lx->pos++;
        while (lx->pos < n && is_digit((unsigned char)s[lx->pos])) lx->pos++;
    }
    if (lx->pos < n && (s[lx->pos] == 'e' || s[lx->pos] == 'E')) {
        size_t save = lx->pos;
        lx->pos++;
        if (lx->pos < n && (s[lx->pos] == '+' || s[lx->pos] == '-')) lx->pos++;
        if (lx->pos < n && is_digit((unsigned char)s[lx->pos])) {
            k = TK_FLOAT;
            while (lx->pos < n && is_digit((unsigned char)s[lx->pos])) lx->pos++;
        } else {
            lx->pos = save;
            lx->pos++;
            while (lx->pos < n && is_ident_char((unsigned char)s[lx->pos])) lx->pos++;
            return make(lx, TK_ERROR, start);
        }
    }
    if (lx->pos < n && is_ident_char((unsigned char)s[lx->pos])) {
        while (lx->pos < n && is_ident_char((unsigned char)s[lx->pos])) lx->pos++;
        return make(lx, TK_ERROR, start);
    }
    return make(lx, k, start);
}

Token lexer_next(Lexer *lx) {
    skip_space_and_comments(lx);
    size_t start = lx->pos;
    if (lx->pos >= lx->len) return make(lx, TK_EOF, start);
    const char *s = lx->src;
    unsigned char c = (unsigned char)s[lx->pos];
    unsigned char c1 = lx->pos + 1 < lx->len ? (unsigned char)s[lx->pos + 1] : 0;

    if ((c == 'x' || c == 'X') && c1 == '\'') {
        lx->pos++;
        Token t = quoted(lx, '\'', TK_BLOB, start);
        return t;
    }
    if (is_ident_start(c)) {
        while (lx->pos < lx->len && is_ident_char((unsigned char)s[lx->pos])) lx->pos++;
        return make(lx, TK_IDENT, start);
    }
    if (is_digit(c) || (c == '.' && is_digit(c1))) return number(lx, start);
    switch (c) {
    case '\'': return quoted(lx, '\'', TK_STRING, start);
    case '"': return quoted(lx, '"', TK_QIDENT, start);
    case '`': return quoted(lx, '`', TK_QIDENT, start);
    case '[': return quoted(lx, ']', TK_QIDENT, start);
    case '?':
        lx->pos++;
        while (lx->pos < lx->len && is_digit((unsigned char)s[lx->pos])) lx->pos++;
        return make(lx, TK_PARAM, start);
    default: break;
    }
    static const char *ops3[] = {"->>"};
    static const char *ops2[] = {"||", "==", "!=", "<>", "<=", ">=", "<<", ">>", "->"};
    for (size_t i = 0; i < sizeof ops3 / sizeof *ops3; i++) {
        if (lx->len - lx->pos >= 3 && memcmp(s + lx->pos, ops3[i], 3) == 0) {
            lx->pos += 3;
            return make(lx, TK_OP, start);
        }
    }
    for (size_t i = 0; i < sizeof ops2 / sizeof *ops2; i++) {
        if (lx->len - lx->pos >= 2 && memcmp(s + lx->pos, ops2[i], 2) == 0) {
            lx->pos += 2;
            return make(lx, TK_OP, start);
        }
    }
    if (strchr("+-*/%(),.;=<>&|~", c) && c) {
        lx->pos++;
        return make(lx, TK_OP, start);
    }
    /* Unknown byte: consume one whole UTF-8 sequence for a clean message. */
    lx->pos++;
    while (lx->pos < lx->len && ((unsigned char)s[lx->pos] & 0xC0) == 0x80) lx->pos++;
    return make(lx, TK_ERROR, start);
}

bool tok_is_kw(const Token *t, const char *kw) {
    if (t->kind != TK_IDENT) return false;
    size_t n = strlen(kw);
    return t->n == n && ascii_casecmp_n(t->p, n, kw, n) == 0;
}

bool tok_is_op(const Token *t, const char *op) {
    if (t->kind != TK_OP) return false;
    size_t n = strlen(op);
    return t->n == n && memcmp(t->p, op, n) == 0;
}
