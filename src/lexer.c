#include "lexer.h"
#include "util.h"

#include <string.h>

/* Byte classes: one table lookup per byte in the scanning loops. */
enum { C_SPACE = 1, C_DIGIT = 2, C_START = 4, C_IDENT = 8, C_HEX = 16 };
static const uint8_t CLS[256] = {
     0,  0,  0,  0,  0,  0,  0,  0,  0,  1,  1,  1,  1,  1,  0,  0,
     0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,
     1,  0,  0,  0,  8,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,
    26, 26, 26, 26, 26, 26, 26, 26, 26, 26,  0,  0,  0,  0,  0,  0,
     0, 28, 28, 28, 28, 28, 28, 12, 12, 12, 12, 12, 12, 12, 12, 12,
    12, 12, 12, 12, 12, 12, 12, 12, 12, 12, 12,  0,  0,  0,  0, 12,
     0, 28, 28, 28, 28, 28, 28, 12, 12, 12, 12, 12, 12, 12, 12, 12,
    12, 12, 12, 12, 12, 12, 12, 12, 12, 12, 12,  0,  0,  0,  0,  0,
    12, 12, 12, 12, 12, 12, 12, 12, 12, 12, 12, 12, 12, 12, 12, 12,
    12, 12, 12, 12, 12, 12, 12, 12, 12, 12, 12, 12, 12, 12, 12, 12,
    12, 12, 12, 12, 12, 12, 12, 12, 12, 12, 12, 12, 12, 12, 12, 12,
    12, 12, 12, 12, 12, 12, 12, 12, 12, 12, 12, 12, 12, 12, 12, 12,
    12, 12, 12, 12, 12, 12, 12, 12, 12, 12, 12, 12, 12, 12, 12, 12,
    12, 12, 12, 12, 12, 12, 12, 12, 12, 12, 12, 12, 12, 12, 12, 12,
    12, 12, 12, 12, 12, 12, 12, 12, 12, 12, 12, 12, 12, 12, 12, 12,
    12, 12, 12, 12, 12, 12, 12, 12, 12, 12, 12, 12, 12, 12, 12, 12,
};

static bool is_a(char c, int k) { return CLS[(unsigned char)c] & k; }

/* End of the run of class-k bytes from i. */
static size_t run(const char *s, size_t n, size_t i, int k) {
    while (i < n && is_a(s[i], k)) i++;
    return i;
}

void lexer_init(Lexer *lx, const char *src, size_t len) {
    lx->src = src;
    lx->len = len;
    lx->pos = 0;
}

static size_t skip_space_and_comments(const char *s, size_t n, size_t i) {
    for (;;) {
        i = run(s, n, i, C_SPACE);
        if (i + 1 >= n) return i;
        if (s[i] == '-' && s[i + 1] == '-') {
            const char *e = memchr(s + i, '\n', n - i);
            i = e ? (size_t)(e - s) : n;
        } else if (s[i] == '/' && s[i + 1] == '*') {
            i += 2;
            while (i < n && !(s[i] == '*' && i + 1 < n && s[i + 1] == '/')) i++;
            i = i + 2 <= n ? i + 2 : n;
        } else if (i + 3 <= n && memcmp(s + i, "\xEF\xBB\xBF", 3) == 0) { /* (a byte order mark, as some editors put before a text) */
            i += 3;
        } else {
            return i;
        }
    }
}

static Token make(Lexer *lx, TokKind k, size_t start, size_t end) {
    lx->pos = end;
    Token t = {k, (uint32_t)start, (uint32_t)(end - start), lx->src + start};
    return t;
}

/* Quoted text with doubled quote as escape; s[start + skip] is the opening quote. */
static Token quoted(Lexer *lx, char close, TokKind kind, size_t start, size_t skip) {
    const char *s = lx->src;
    size_t n = lx->len, i = start + skip + 1;
    while (i < n) {
        const char *q = memchr(s + i, close, n - i);
        if (!q) break;
        i = (size_t)(q - s);
        if (close != ']' && i + 1 < n && s[i + 1] == close) {
            i += 2;
            continue;
        }
        return make(lx, kind, start, i + 1);
    }
    return make(lx, TK_ERROR, start, n);
}

/* A run of digits, a single _ between any two of them (1_000; SQLite 3.46). */
static size_t digits(const char *s, size_t n, size_t i, unsigned char cls) {
    size_t e = run(s, n, i, cls);
    while (e > i && e + 1 < n && s[e] == '_' && is_a(s[e + 1], cls)) e = run(s, n, e + 1, cls);
    return e;
}

static Token number(Lexer *lx, size_t start) {
    const char *s = lx->src;
    size_t n = lx->len, i = start;
    if (s[i] == '0' && i + 1 < n && (s[i + 1] == 'x' || s[i + 1] == 'X')) {
        size_t h = i + 2;
        i = digits(s, n, h, C_HEX);
        if (i == h || (i < n && is_a(s[i], C_IDENT))) return make(lx, TK_ERROR, start, run(s, n, i, C_IDENT));
        return make(lx, TK_INTEGER, start, i);
    }
    TokKind k = TK_INTEGER;
    i = digits(s, n, i, C_DIGIT);
    if (i < n && s[i] == '.') {
        k = TK_FLOAT;
        i = digits(s, n, i + 1, C_DIGIT);
    }
    if (i < n && (s[i] == 'e' || s[i] == 'E')) {
        size_t j = i + 1;
        if (j < n && (s[j] == '+' || s[j] == '-')) j++;
        if (j < n && is_a(s[j], C_DIGIT)) {
            k = TK_FLOAT;
            i = digits(s, n, j, C_DIGIT);
        } else {
            return make(lx, TK_ERROR, start, run(s, n, i + 1, C_IDENT));
        }
    }
    if (i < n && is_a(s[i], C_IDENT)) return make(lx, TK_ERROR, start, run(s, n, i, C_IDENT));
    return make(lx, k, start, i);
}

size_t lexer_space_end(const char *s, size_t n, size_t i) { return run(s, n, i, C_SPACE); }

bool lexer_name_start(char c) { return is_a(c, C_START); }

bool lexer_name_char(char c) { return is_a(c, C_IDENT); }

size_t lexer_name_end(const char *s, size_t n, size_t i) { return run(s, n, i + 1, C_IDENT); }

TokKind lexer_decimal(const char *s, size_t n, size_t i, size_t *end) {
    if (s[i] == '0' && i + 1 < n && (s[i + 1] == 'x' || s[i + 1] == 'X')) return TK_ERROR;
    TokKind k = TK_INTEGER; /* (as number) */
    i = run(s, n, i, C_DIGIT);
    if (i < n && s[i] == '.') {
        k = TK_FLOAT;
        i = run(s, n, i + 1, C_DIGIT);
    }
    if (i < n && (s[i] == 'e' || s[i] == 'E')) {
        size_t j = i + 1;
        if (j < n && (s[j] == '+' || s[j] == '-')) j++;
        if (!(j < n && is_a(s[j], C_DIGIT))) return TK_ERROR;
        k = TK_FLOAT;
        i = run(s, n, j, C_DIGIT);
    }
    if (i < n && is_a(s[i], C_IDENT)) return TK_ERROR;
    *end = i;
    return k;
}

size_t lexer_string_end(const char *s, size_t n, size_t i) {
    i++;
    while (i < n) { /* (as quoted) */
        const char *q = memchr(s + i, '\'', n - i);
        if (!q) return 0;
        i = (size_t)(q - s);
        if (i + 1 < n && s[i + 1] == '\'') {
            i += 2;
            continue;
        }
        return i + 1;
    }
    return 0;
}

static Token lexer_slow(Lexer *lx, size_t start);

/* Inlined path for the commonest tokens: ( ) , ; after at most one space
 * (half the tokens of an INSERT; the full path saves six registers). */
Token lexer_next(Lexer *lx) {
    const char *s = lx->src;
    size_t i = lx->pos, n = lx->len;
    if (i < n && s[i] == ' ') i++;
    if (i < n) {
        char c = s[i];
        if (c == ',' || c == '(' || c == ')' || c == ';') {
            lx->pos = i + 1;
            Token t = {TK_OP, (uint32_t)i, 1, s + i};
            return t;
        }
    }
    return lexer_slow(lx, i);
}

static Token lexer_slow(Lexer *lx, size_t from) {
    const char *s = lx->src;
    size_t n = lx->len;
    size_t start = skip_space_and_comments(s, n, from);
    if (start >= n) return make(lx, TK_EOF, start, start);
    unsigned char c = (unsigned char)s[start];
    unsigned char c1 = start + 1 < n ? (unsigned char)s[start + 1] : 0;

    if ((c == 'x' || c == 'X') && c1 == '\'') return quoted(lx, '\'', TK_BLOB, start, 1);
    if (is_a((char)c, C_START)) return make(lx, TK_IDENT, start, run(s, n, start + 1, C_IDENT));
    if (is_a((char)c, C_DIGIT) || (c == '.' && is_a((char)c1, C_DIGIT))) return number(lx, start);
    size_t two = 0;
    switch (c) {
    case '\'': return quoted(lx, '\'', TK_STRING, start, 0);
    case '"': return quoted(lx, '"', TK_QIDENT, start, 0);
    case '`': return quoted(lx, '`', TK_QIDENT, start, 0);
    case '[': return quoted(lx, ']', TK_QIDENT, start, 0);
    case '?': return make(lx, TK_PARAM, start, run(s, n, start + 1, C_DIGIT));
    case ':':
    case '@':
    case '$': /* :name, @name, $name (a lone ':' is no token) */
        if (is_a((char)c1, C_IDENT)) return make(lx, TK_PARAM, start, run(s, n, start + 1, C_IDENT));
        break;
    /* operators: the longest of ->> -> || == != <> <= >= << >> first */
    case '-':
        if (c1 == '>') two = start + 2 < n && s[start + 2] == '>' ? 3 : 2;
        else two = 1;
        break;
    case '|': two = c1 == '|' ? 2 : 1; break;
    case '=': two = c1 == '=' ? 2 : 1; break;
    case '!': two = c1 == '=' ? 2 : 0; break;
    case '<': two = c1 == '>' || c1 == '=' || c1 == '<' ? 2 : 1; break;
    case '>': two = c1 == '=' || c1 == '>' ? 2 : 1; break;
    case '+': case '*': case '/': case '%': case '(': case ')': case ',': case '.': case ';': case '&': case '~':
        two = 1;
        break;
    default: break;
    }
    if (two) return make(lx, TK_OP, start, start + two);
    /* Unknown byte: consume one whole UTF-8 sequence for a clean message. */
    size_t i = start + 1;
    while (i < n && ((unsigned char)s[i] & 0xC0) == 0x80) i++;
    return make(lx, TK_ERROR, start, i);
}
