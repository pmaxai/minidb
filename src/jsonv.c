/* JSON values for the SQL JSON functions (jsonv.h). */
#include "jsonv.h"

#include "util.h"
#include "vector.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

Jv *jv_new(Arena *a, JvType t) {
    Jv *v = arena_alloc(a, sizeof *v);
    v->t = t;
    return v;
}

void jv_push(Arena *a, Jv *c, Jv *kid) {
    if (c->nk == c->cap) {
        uint32_t cap = c->cap ? c->cap * 2 : 4;
        Jv **k = arena_alloc_raw(a, sizeof *k * cap);
        if (c->nk) memcpy(k, c->kids, sizeof *k * c->nk);
        c->kids = k;
        c->cap = cap;
    }
    c->kids[c->nk++] = kid;
}

/* ---- parsing (JSON5 accepted) ---- */

typedef struct JP {
    Arena *a;
    const char *s;
    size_t n, i;
    int depth;
    bool json5;
} JP;

/* Whitespace and comments (JSON5 adds \v \f, U+00A0, U+FEFF, U+2028,
 * U+2029, other Unicode spaces and comments). */
static void ws(JP *p) {
    for (;;) {
        if (p->i >= p->n) return;
        unsigned char c = (unsigned char)p->s[p->i];
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
            p->i++;
            continue;
        }
        if (c == '\v' || c == '\f') {
            p->json5 = true;
            p->i++;
            continue;
        }
        if (c == '/' && p->i + 1 < p->n && p->s[p->i + 1] == '/') {
            p->json5 = true;
            while (p->i < p->n && p->s[p->i] != '\n') p->i++;
            continue;
        }
        if (c == '/' && p->i + 1 < p->n && p->s[p->i + 1] == '*') {
            p->json5 = true;
            size_t j = p->i + 2;
            while (j + 1 < p->n && !(p->s[j] == '*' && p->s[j + 1] == '/')) j++;
            if (j + 1 >= p->n) return; /* unterminated: the caller fails */
            p->i = j + 2;
            continue;
        }
        const unsigned char *u = (const unsigned char *)p->s + p->i;
        size_t left = p->n - p->i;
        if (c == 0xC2 && left >= 2 && u[1] == 0xA0) {
            p->json5 = true;
            p->i += 2;
            continue;
        }
        if (c == 0xEF && left >= 3 && u[1] == 0xBB && u[2] == 0xBF) {
            p->json5 = true;
            p->i += 3;
            continue;
        }
        if (c == 0xE2 && left >= 3 && u[1] == 0x80 && (u[2] == 0xA8 || u[2] == 0xA9 || (u[2] >= 0x80 && u[2] <= 0x8A) ||
                                                        u[2] == 0xAF)) {
            p->json5 = true;
            p->i += 3;
            continue;
        }
        if (c == 0xE2 && left >= 3 && u[1] == 0x81 && u[2] == 0x9F) {
            p->json5 = true;
            p->i += 3;
            continue;
        }
        if (c == 0xE3 && left >= 3 && u[1] == 0x80 && u[2] == 0x80) {
            p->json5 = true;
            p->i += 3;
            continue;
        }
        return;
    }
}

static int hexv(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static void put_u00(StrBuf *sb, unsigned c) {
    static const char hx[] = "0123456789abcdef";
    sb_puts(sb, "\\u00");
    sb_putc(sb, hx[(c >> 4) & 15]);
    sb_putc(sb, hx[c & 15]);
}

static bool word_ends(const JP *p, size_t i) {
    const char c = i < p->n ? p->s[i] : ' ';
    return !((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'));
}

/* Not a value: the place of the error is `at`. */
static Jv *wrong(JP *p, size_t at) {
    p->i = at;
    return NULL;
}

/* Where the string that starts at i and ends with q goes wrong: after the
 * backslash of a bad escape, or at the end of the text. */
static size_t string_error(const JP *p, size_t i, char q) {
    for (; i < p->n && p->s[i] != q; i++) {
        if (p->s[i] != '\\') continue;
        const char *s = p->s + ++i;
        const size_t left = p->n - i;
        const char e = left ? *s : 0;
        const size_t hex = e == 'u' ? 4 : e == 'x' ? 2 : 0;
        for (size_t k = 1; k <= hex; k++) {
            if (k >= left || hexv(s[k]) < 0) return i;
        }
        if (e == '0' && left > 1 && s[1] >= '0' && s[1] <= '9') return i;
        if (!hex && !(e && strchr("\"\\/bfnrt'v0\n\r", e)) && !(left > 2 && memcmp(s, "\xE2\x80", 2) == 0 && (s[2] == '\xA8' || s[2] == '\xA9'))) return i;
    }
    return p->n;
}

/* A string starting at p->i (quote q): its canonical escaped content
 * (as written where it is canonical already). */
static Jv *parse_string(JP *p) {
    char q = p->s[p->i];
    if (q == '\'') p->json5 = true;
    size_t start = ++p->i;
    bool canon = q == '"';
    /* first pass: is it canonical as written? */
    size_t j = start;
    for (; j < p->n && p->s[j] != q; j++) {
        unsigned char c = (unsigned char)p->s[j];
        if (c < 0x20) canon = false;
        if (c == '\\') {
            if (j + 1 >= p->n) return wrong(p, string_error(p, start, q));
            char e = p->s[j + 1];
            if (e == 'u') {
                if (j + 5 >= p->n) return wrong(p, string_error(p, start, q));
                for (int k = 2; k < 6; k++) {
                    if (hexv(p->s[j + (size_t)k]) < 0) return wrong(p, string_error(p, start, q));
                }
                j += 5;
                continue;
            }
            if (!e || !strchr("\"\\/bfnrt", e)) canon = false;
            j++;
        }
    }
    if (j >= p->n) return wrong(p, string_error(p, start, q));
    Jv *v = jv_new(p->a, JV_TEXT);
    v->raw_n = (uint32_t)(j - start);
    if (canon) {
        v->s = p->s + start;
        v->n = (uint32_t)(j - start);
        p->i = j + 1;
        return v;
    }
    p->json5 = true;
    StrBuf sb;
    sb_init(&sb);
    bool ok = true, forms = false; /* forms: something only JSON5 writes this way */
    for (size_t k = start; k < j && ok; k++) {
        unsigned char c = (unsigned char)p->s[k];
        if (c < 0x20 || c == '"' || (c == '\\' && !strchr("\"\\/bfnrtu", p->s[k + 1]))) forms = true;
        if (c == '"') {
            sb_puts(&sb, "\\\"");
        } else if (c < 0x20) {
            if (c == '\b') sb_puts(&sb, "\\b");
            else if (c == '\f') sb_puts(&sb, "\\f");
            else if (c == '\n') sb_puts(&sb, "\\n");
            else if (c == '\r') sb_puts(&sb, "\\r");
            else if (c == '\t') sb_puts(&sb, "\\t");
            else put_u00(&sb, c);
        } else if (c == '\\') {
            char e = p->s[++k];
            switch (e) {
            case '"': case '\\': case '/': case 'b': case 'f': case 'n': case 'r': case 't':
                sb_putc(&sb, '\\');
                sb_putc(&sb, e);
                break;
            case 'u':
                sb_append(&sb, p->s + k - 1, 6);
                k += 4;
                break;
            case '\'': sb_putc(&sb, '\''); break;
            case 'v': put_u00(&sb, 0x0b); break;
            case '0':
                if (k + 1 < j && p->s[k + 1] >= '0' && p->s[k + 1] <= '9') ok = false;
                else put_u00(&sb, 0);
                break;
            case 'x': {
                int h1 = k + 2 < j + 1 ? hexv(p->s[k + 1]) : -1, h2 = k + 2 < j + 1 ? hexv(p->s[k + 2]) : -1;
                if (h1 < 0 || h2 < 0) {
                    ok = false;
                    break;
                }
                put_u00(&sb, (unsigned)(h1 * 16 + h2));
                k += 2;
                break;
            }
            case '\r':
                if (k + 1 < j && p->s[k + 1] == '\n') k++;
                break;
            case '\n': break;
            default: {
                /* \ + U+2028 / U+2029: a line continuation */
                const unsigned char *u = (const unsigned char *)p->s + k;
                if (k + 2 < j && u[0] == 0xE2 && u[1] == 0x80 && (u[2] == 0xA8 || u[2] == 0xA9)) {
                    k += 2;
                } else {
                    ok = false;
                }
            }
            }
        } else {
            sb_putc(&sb, (char)c);
        }
    }
    if (ok) {
        v->s = arena_strndup(p->a, sb.buf ? sb.buf : "", sb.len);
        v->n = (uint32_t)sb.len;
        if (forms) v->raw = p->s + start;
    }
    sb_free(&sb);
    p->i = j + 1;
    return ok ? v : wrong(p, string_error(p, start, q));
}

static bool word_at(JP *p, const char *w) {
    size_t l = strlen(w);
    return p->i + l <= p->n && memcmp(p->s + p->i, w, l) == 0;
}

static bool ident_char(unsigned char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '$' ||
           c >= 0x80;
}

/* The name w (small letters) in letters of either case. */
static bool name_at(const JP *p, const char *w) {
    size_t i = p->i;
    while (*w && i < p->n && (p->s[i] | 0x20) == *w) w++, i++;
    return !*w && word_ends(p, i);
}

static Jv *parse_number(JP *p) {
    size_t st = p->i;
    const char *s = p->s;
    bool neg = false, plus = false;
    if (s[p->i] == '-') neg = true, p->i++;
    else if (s[p->i] == '+') plus = true, p->i++;
    const bool inf = name_at(p, "inf"); /* (SQLite reads this and the names below, too) */
    if (inf || name_at(p, "infinity")) {
        p->i += inf ? 3 : 8;
        p->json5 = true;
        Jv *v = jv_new(p->a, JV_REAL);
        v->s = neg ? "-9e999" : "9e999";
        v->n = v->raw_n = neg ? 6 : 5;
        return v;
    }
    const size_t nan = name_at(p, "nan") ? 3 : name_at(p, "qnan") || name_at(p, "snan") ? 4 : 0;
    if (nan && !neg && !plus) {
        p->i += nan;
        p->json5 = true;
        return jv_new(p->a, JV_NULL);
    }
    if (p->i + 1 < p->n && s[p->i] == '0' && (s[p->i + 1] == 'x' || s[p->i + 1] == 'X')) {
        size_t j = p->i + 2;
        uint64_t x = 0;
        bool big = false;
        while (j < p->n && hexv(s[j]) >= 0) {
            if (x >> 60) big = true;
            x = x * 16 + (uint64_t)hexv(s[j]);
            j++;
        }
        if (j == p->i + 2) return wrong(p, p->i + 1);
        p->i = j;
        p->json5 = true;
        char buf[40];
        Jv *v;
        if (big || x > (uint64_t)INT64_MAX + (neg ? 1 : 0)) {
            v = jv_new(p->a, JV_REAL);
            snprintf(buf, sizeof buf, "%s%.17g", neg ? "-" : "", (double)x);
        } else {
            v = jv_new(p->a, JV_INT);
            snprintf(buf, sizeof buf, "%s%llu", neg ? "-" : "", (unsigned long long)x);
        }
        v->s = arena_strndup(p->a, buf, strlen(buf));
        v->n = (uint32_t)strlen(buf);
        v->raw_n = (uint32_t)(p->i - st - (plus ? 1 : 0));
        v->raw = s + st + (plus ? 1 : 0);
        return v;
    }
    size_t d0 = p->i;
    bool lead_dot = false, trail_dot = false, real = false;
    while (p->i < p->n && s[p->i] >= '0' && s[p->i] <= '9') p->i++;
    size_t intd = p->i - d0;
    if (intd > 1 && s[d0] == '0') return wrong(p, st + 1); /* leading zeros */
    if (p->i < p->n && s[p->i] == '.') {
        real = true;
        p->i++;
        size_t f0 = p->i;
        while (p->i < p->n && s[p->i] >= '0' && s[p->i] <= '9') p->i++;
        if (p->i == f0) trail_dot = true;
        if (!intd) lead_dot = true;
        if (!intd && p->i == f0) return wrong(p, neg || plus ? p->i : st);
    } else if (!intd) {
        return wrong(p, st);
    }
    if (p->i < p->n && (s[p->i] == 'e' || s[p->i] == 'E')) {
        size_t j = p->i + 1;
        if (j < p->n && (s[j] == '+' || s[j] == '-')) j++;
        if (!(j < p->n && s[j] >= '0' && s[j] <= '9')) return wrong(p, j - 1); /* (at the e or its sign) */
        while (j < p->n && s[j] >= '0' && s[j] <= '9') j++;
        p->i = j;
        real = true;
    }
    Jv *v = jv_new(p->a, real ? JV_REAL : JV_INT);
    v->raw_n = (uint32_t)(p->i - st - (plus ? 1 : 0));
    if (!plus && !lead_dot && !trail_dot) {
        v->s = s + st;
        v->n = (uint32_t)(p->i - st);
        return v;
    }
    p->json5 = true;
    StrBuf sb;
    sb_init(&sb);
    if (neg) sb_putc(&sb, '-');
    if (lead_dot) sb_putc(&sb, '0');
    for (size_t k = d0; k < p->i; k++) {
        sb_putc(&sb, s[k]);
        if (s[k] == '.' && trail_dot && (k + 1 >= p->i || s[k + 1] < '0' || s[k + 1] > '9')) sb_putc(&sb, '0');
    }
    v->s = arena_strndup(p->a, sb.buf, sb.len);
    v->n = (uint32_t)sb.len;
    if (lead_dot || trail_dot) v->raw = s + st + (plus ? 1 : 0);
    sb_free(&sb);
    return v;
}

static Jv *parse_value(JP *p);

static Jv *parse_key(JP *p) {
    if (p->i >= p->n) return NULL;
    char c = p->s[p->i];
    if (c == '"' || c == '\'') return parse_string(p);
    /* JSON5: an identifier */
    size_t st = p->i;
    if ((unsigned char)c < 0x80 && !((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c == '$')) {
        return NULL;
    }
    while (p->i < p->n && ident_char((unsigned char)p->s[p->i])) p->i++;
    p->json5 = true;
    Jv *v = jv_new(p->a, JV_TEXT);
    v->s = p->s + st;
    v->n = v->raw_n = (uint32_t)(p->i - st);
    return v;
}

static Jv *parse_value(JP *p) {
    const size_t from = p->i;
    ws(p);
    if (p->i >= p->n) return wrong(p, from);
    const char c = p->s[p->i];
    if (++p->depth > 1000 && (c == '{' || c == '[')) return NULL;
    Jv *v = NULL;
    if (c == '{') {
        p->i++;
        v = jv_new(p->a, JV_OBJECT);
        ws(p);
        if (p->i < p->n && p->s[p->i] == '}') {
            p->i++;
        } else {
            for (;;) {
                ws(p);
                if (p->i < p->n && p->s[p->i] == '}' && v->nk) { /* trailing comma */
                    p->json5 = true;
                    p->i++;
                    break;
                }
                Jv *k = parse_key(p);
                if (!k) return NULL;
                ws(p);
                if (p->i >= p->n || p->s[p->i] != ':') return NULL;
                p->i++;
                Jv *val = parse_value(p);
                if (!val) return NULL;
                jv_push(p->a, v, k);
                jv_push(p->a, v, val);
                ws(p);
                if (p->i < p->n && p->s[p->i] == ',') {
                    p->i++;
                    continue;
                }
                if (p->i < p->n && p->s[p->i] == '}') {
                    p->i++;
                    break;
                }
                return NULL;
            }
        }
    } else if (c == '[') {
        p->i++;
        v = jv_new(p->a, JV_ARRAY);
        size_t at = p->i;
        ws(p);
        if (p->i < p->n && p->s[p->i] == ']') {
            p->i++;
        } else {
            for (;;) {
                ws(p);
                if (p->i >= p->n) return wrong(p, at);
                if (p->i < p->n && p->s[p->i] == ']' && v->nk) {
                    p->json5 = true;
                    p->i++;
                    break;
                }
                Jv *e = parse_value(p);
                if (!e) return NULL;
                jv_push(p->a, v, e);
                ws(p);
                if (p->i < p->n && p->s[p->i] == ',') {
                    at = ++p->i;
                    continue;
                }
                if (p->i < p->n && p->s[p->i] == ']') {
                    p->i++;
                    break;
                }
                return NULL;
            }
        }
    } else if (c == '"' || c == '\'') {
        v = parse_string(p);
    } else if (word_at(p, "true") && word_ends(p, p->i + 4)) {
        p->i += 4;
        v = jv_new(p->a, JV_TRUE);
    } else if (word_at(p, "false") && word_ends(p, p->i + 5)) {
        p->i += 5;
        v = jv_new(p->a, JV_FALSE);
    } else if (word_at(p, "null") && word_ends(p, p->i + 4)) {
        p->i += 4;
        v = jv_new(p->a, JV_NULL);
    } else if (c == '-' || c == '+' || c == '.' || (c >= '0' && c <= '9') || (c && strchr("IiNnQqSs", c))) {
        v = parse_number(p);
    }
    p->depth--;
    return v;
}

size_t jv_error(Arena *a, const char *s, size_t n) {
    JP p = {a, s, n, 0, 0, false};
    const Jv *v = parse_value(&p);
    if (v) ws(&p);
    if (v && p.i == p.n) return 0;
    size_t at = 1;
    for (size_t i = 0; i < p.i && i < n; i++) at += ((unsigned char)s[i] & 0xC0) != 0x80;
    return at;
}

Jv *jv_parse(Arena *a, const char *s, size_t n, bool *json5) {
    JP p = {a, s, n, 0, 0, false};
    Jv *v = parse_value(&p);
    if (!v) return NULL;
    ws(&p);
    if (p.i != p.n) return NULL;
    if (json5) *json5 = p.json5;
    return v;
}

/* ---- writing ---- */

void jv_write(StrBuf *sb, const Jv *v) {
    switch (v->t) {
    case JV_NULL: sb_puts(sb, "null"); break;
    case JV_TRUE: sb_puts(sb, "true"); break;
    case JV_FALSE: sb_puts(sb, "false"); break;
    case JV_INT:
    case JV_REAL: sb_append(sb, v->s, v->n); break;
    case JV_TEXT:
        sb_putc(sb, '"');
        sb_append(sb, v->s, v->n);
        sb_putc(sb, '"');
        break;
    case JV_ARRAY:
        sb_putc(sb, '[');
        for (uint32_t i = 0; i < v->nk; i++) {
            if (i) sb_putc(sb, ',');
            jv_write(sb, v->kids[i]);
        }
        sb_putc(sb, ']');
        break;
    case JV_OBJECT:
        sb_putc(sb, '{');
        for (uint32_t i = 0; i + 1 < v->nk; i += 2) {
            if (i) sb_putc(sb, ',');
            jv_write(sb, v->kids[i]);
            sb_putc(sb, ':');
            jv_write(sb, v->kids[i + 1]);
        }
        sb_putc(sb, '}');
        break;
    }
}

static void put_utf8(StrBuf *sb, uint32_t c) {
    if (c < 0x80) {
        sb_putc(sb, (char)c);
    } else if (c < 0x800) {
        sb_putc(sb, (char)(0xC0 | (c >> 6)));
        sb_putc(sb, (char)(0x80 | (c & 0x3F)));
    } else if (c < 0x10000) {
        sb_putc(sb, (char)(0xE0 | (c >> 12)));
        sb_putc(sb, (char)(0x80 | ((c >> 6) & 0x3F)));
        sb_putc(sb, (char)(0x80 | (c & 0x3F)));
    } else {
        sb_putc(sb, (char)(0xF0 | (c >> 18)));
        sb_putc(sb, (char)(0x80 | ((c >> 12) & 0x3F)));
        sb_putc(sb, (char)(0x80 | ((c >> 6) & 0x3F)));
        sb_putc(sb, (char)(0x80 | (c & 0x3F)));
    }
}

Value jv_unescape(Arena *a, const char *s, size_t n) {
    if (!memchr(s, '\\', n)) return v_text(s, (uint32_t)n);
    StrBuf sb;
    sb_init(&sb);
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if (c != '\\' || i + 1 >= n) {
            sb_putc(&sb, c);
            continue;
        }
        char e = s[++i];
        switch (e) {
        case 'b': sb_putc(&sb, '\b'); break;
        case 'f': sb_putc(&sb, '\f'); break;
        case 'n': sb_putc(&sb, '\n'); break;
        case 'r': sb_putc(&sb, '\r'); break;
        case 't': sb_putc(&sb, '\t'); break;
        case 'u': {
            uint32_t u = 0;
            for (int k = 1; k <= 4 && i + (size_t)k < n; k++) u = u * 16 + (uint32_t)hexv(s[i + (size_t)k]);
            i += 4;
            if (u >= 0xD800 && u < 0xDC00 && i + 6 < n + 0 && s[i + 1] == '\\' && s[i + 2] == 'u') {
                uint32_t lo = 0;
                for (int k = 3; k <= 6; k++) lo = lo * 16 + (uint32_t)hexv(s[i + (size_t)k]);
                if (lo >= 0xDC00 && lo < 0xE000) {
                    u = 0x10000 + ((u - 0xD800) << 10) + (lo - 0xDC00);
                    i += 6;
                }
            }
            put_utf8(&sb, u);
            break;
        }
        default: sb_putc(&sb, e); break;
        }
    }
    Value v = v_text(arena_strndup(a, sb.buf ? sb.buf : "", sb.len), (uint32_t)sb.len);
    sb_free(&sb);
    return v;
}

Value jv_to_sql(Arena *a, const Jv *v) {
    switch (v->t) {
    case JV_NULL: return v_null();
    case JV_TRUE: return v_int(1);
    case JV_FALSE: return v_int(0);
    case JV_INT: {
        bool whole;
        Value x = text_to_number(v->s, v->n, &whole);
        if (x.type == VT_INT) return x;
        return v_real(x.type == VT_REAL ? x.u.r : 0);
    }
    case JV_REAL: {
        double r;
        const char *s = v->s;
        size_t n = v->n;
        bool neg = n && s[0] == '-';
        if (neg) s++, n--;
        if (parse_double(s, n, &r) == 0) r = 0;
        return v_real(neg ? -r : r);
    }
    case JV_TEXT: return jv_unescape(a, v->s, v->n);
    default: {
        StrBuf sb;
        sb_init(&sb);
        jv_write(&sb, v);
        Value t = v_text(arena_strndup(a, sb.buf, sb.len), (uint32_t)sb.len);
        sb_free(&sb);
        return t;
    }
    }
}

const char *jv_type_name(const Jv *v) {
    static const char *const names[] = {"null", "true", "false", "integer", "real", "text", "array", "object"};
    return names[v->t];
}

void jv_escape(StrBuf *sb, const char *s, size_t n) {
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '"') sb_puts(sb, "\\\"");
        else if (c == '\\') sb_puts(sb, "\\\\");
        else if (c >= 0x20) sb_putc(sb, (char)c);
        else if (c == '\b') sb_puts(sb, "\\b");
        else if (c == '\f') sb_puts(sb, "\\f");
        else if (c == '\n') sb_puts(sb, "\\n");
        else if (c == '\r') sb_puts(sb, "\\r");
        else if (c == '\t') sb_puts(sb, "\\t");
        else put_u00(sb, c);
    }
}

bool fn_printf_text(Arena *a, const char *fmt, Value arg, StrBuf *sb);

Jv *jv_from_sql(Arena *a, Value v, bool is_json) {
    switch (v.type) {
    case VT_NULL: return jv_new(a, JV_NULL);
    case VT_INT: {
        char buf[24];
        int n = snprintf(buf, sizeof buf, "%lld", (long long)v.u.i);
        Jv *j = jv_new(a, JV_INT);
        j->s = arena_strndup(a, buf, (size_t)n);
        j->n = j->raw_n = (uint32_t)n;
        return j;
    }
    case VT_REAL: {
        StrBuf sb;
        sb_init(&sb);
        if (isnan(v.u.r)) {
            sb_free(&sb);
            return jv_new(a, JV_NULL);
        }
        fn_printf_text(a, "%!0.15g", v, &sb); /* as SQLite writes reals in JSON (3.55: 17 digits) */
        Jv *j = jv_new(a, JV_REAL);
        j->s = arena_strndup(a, sb.buf ? sb.buf : "0.0", sb.buf ? sb.len : 3);
        j->n = j->raw_n = (uint32_t)(sb.buf ? sb.len : 3);
        sb_free(&sb);
        return j;
    }
    case VT_TEXT: {
        if (is_json) {
            Jv *j = jv_parse(a, v.u.s, v.n, NULL);
            if (j) return j;
        }
        StrBuf sb;
        sb_init(&sb);
        jv_escape(&sb, v.u.s, v.n);
        Jv *j = jv_new(a, JV_TEXT);
        j->s = arena_strndup(a, sb.buf ? sb.buf : "", sb.len);
        j->n = j->raw_n = (uint32_t)sb.len;
        sb_free(&sb);
        return j;
    }
    case VT_VECTOR: {
        StrBuf sb;
        sb_init(&sb);
        vector_to_json(&sb, v.u.v, v.n);
        Jv *arr = jv_parse(a, arena_strndup(a, sb_cstr(&sb), sb.len), sb.len, NULL);
        sb_free(&sb);
        return arr;
    }
    default: return NULL;
    }
}

/* ---- paths (parsed step by step while walking, as SQLite does: a
 * malformed step is an error only when the walk reaches it) ---- */

/* A key as a path names it. */
typedef struct PathKey {
    const char *s; /* as written; */
    size_t n;
    Jv *esc;       /* … between quotes and with a backslash: as in a JSON text, so this is the label (else NULL) */
} PathKey;

/* Does object label k (escaped content) name the same as key? Where one is
 * written with escapes, a zero byte ends both, as in SQLite. */
static bool key_eq(const Jv *k, const PathKey *key) {
    if (!key->esc && k->n == key->n && memcmp(k->s, key->s, k->n) == 0 && !memchr(k->s, '\\', k->n)) return true;
    if (!key->esc && !memchr(k->s, '\\', k->n)) return false;
    Arena tmp;
    arena_init(&tmp, 256);
    const Value x = jv_unescape(&tmp, k->s, k->n), y = key->esc ? jv_unescape(&tmp, key->esc->s, key->esc->n) : v_text(key->s, (uint32_t)key->n);
    const size_t nx = x.n ? strnlen(x.u.s, x.n) : 0, ny = y.n ? strnlen(y.u.s, y.n) : 0;
    const bool eq = nx == ny && (!nx || memcmp(x.u.s, y.u.s, nx) == 0);
    arena_free(&tmp);
    return eq;
}

/* A '.' step at p: the key (made in a) and where the step ends; false = path error. */
static bool key_step(Arena *a, const char *p, const char *end, PathKey *key, const char **next) {
    p++;
    *key = (PathKey){0};
    if (p < end && *p == '"') {
        const char *q = p + 1;
        bool esc = false;
        for (; q < end && *q != '"'; q++) {
            if (*q == '\\' && q + 1 < end) q++, esc = true;
        }
        if (q >= end) return false;
        key->s = p + 1;
        key->n = (size_t)(q - p - 1);
        *next = q + 1;
        if (esc) key->esc = jv_parse(a, p, key->n + 2, NULL); /* (what is no JSON text is taken as it is) */
        return true;
    }
    const char *q = p;
    while (q < end && *q != '.' && *q != '[') q++;
    if (q == p) return false;
    key->s = p;
    key->n = (size_t)(q - p);
    *next = q;
    return true;
}

/* A '[' step at p on an array of n elements: the index (n or more: not
 * there) and where the step ends; false = path error. */
static bool index_step(const char *p, const char *end, uint32_t n, uint64_t *ix, const char **next) {
    const char *q = p + 1;
    uint64_t k = 0;
    while (q < end && *q >= '0' && *q <= '9') {
        if (k < (1ull << 40)) k = k * 10 + (uint64_t)(*q - '0');
        q++;
    }
    if (q - p < 2 || q >= end || *q != ']') {
        if (p + 1 < end && p[1] == '#') {
            k = n;
            q = p + 2;
            if (q + 1 < end && *q == '-' && q[1] >= '0' && q[1] <= '9') {
                uint64_t nn = 0;
                q++;
                while (q < end && *q >= '0' && *q <= '9') {
                    if (nn < (1ull << 40)) nn = nn * 10 + (uint64_t)(*q - '0');
                    q++;
                }
                k = nn > n ? UINT64_MAX : n - nn;
            }
            if (q >= end || *q != ']') return false;
        } else {
            return false;
        }
    }
    *ix = k;
    *next = q + 1;
    return true;
}

static JvRc find_rec(Arena *a, Jv *v, const char *p, const char *end, Jv **out) {
    while (p < end) {
        const char *next;
        if (*p == '.') {
            PathKey key;
            if (!key_step(a, p, end, &key, &next)) return JV_PATHERR;
            if (v->t != JV_OBJECT) return JV_NOTFOUND;
            Jv *f = NULL;
            for (uint32_t i = 0; i + 1 < v->nk; i += 2) {
                if (key_eq(v->kids[i], &key)) {
                    f = v->kids[i + 1];
                    break;
                }
            }
            if (!f) return JV_NOTFOUND;
            v = f;
        } else if (*p == '[') {
            if (v->t != JV_ARRAY) return JV_NOTFOUND;
            uint64_t ix;
            if (!index_step(p, end, v->nk, &ix, &next)) return JV_PATHERR;
            if (ix >= v->nk) return JV_NOTFOUND;
            v = v->kids[ix];
        } else {
            return JV_PATHERR;
        }
        p = next;
    }
    *out = v;
    return JV_FOUND;
}

JvRc jv_find(Jv *root, const char *path, size_t n, Jv **out) {
    *out = NULL;
    if (!n || path[0] != '$') return JV_PATHERR;
    Arena keys;
    arena_init(&keys, 256);
    const JvRc rc = find_rec(&keys, root, path + 1, path + n, out);
    arena_free(&keys);
    return rc;
}

static Jv *key_node(Arena *a, const PathKey *key) {
    if (key->esc) return key->esc;
    StrBuf sb;
    sb_init(&sb);
    jv_escape(&sb, key->s, key->n);
    Jv *k = jv_new(a, JV_TEXT);
    k->s = arena_strndup(a, sb.buf ? sb.buf : "", sb.len);
    k->n = k->raw_n = (uint32_t)sb.len;
    sb_free(&sb);
    return k;
}

static JvRc edit_rec(Arena *a, Jv *v, const char *p, const char *end, JvEdit how, Jv *val);

/* The value the rest of a path makes when it is missing (set/insert):
 * containers on the way, val at the end. */
static JvRc create_rest(Arena *a, const char *p, const char *end, JvEdit how, Jv *val, Jv **out) {
    if (p == end) {
        *out = val;
        return JV_FOUND;
    }
    if (*p != '.' && *p != '[') return JV_PATHERR;
    Jv *c = jv_new(a, *p == '.' ? JV_OBJECT : JV_ARRAY);
    JvRc rc = edit_rec(a, c, p, end, how, val);
    if (rc == JV_FOUND) *out = c;
    return rc;
}

/* One step of an edit on container v (p at '.' or '['). FOUND: the
 * target was there or was created. */
static JvRc edit_rec(Arena *a, Jv *v, const char *p, const char *end, JvEdit how, Jv *val) {
    const char *next;
    if (*p == '.') {
        PathKey key;
        if (!key_step(a, p, end, &key, &next)) return JV_PATHERR;
        if (v->t != JV_OBJECT) return JV_NOTFOUND;
        for (uint32_t i = 0; i + 1 < v->nk; i += 2) {
            if (!key_eq(v->kids[i], &key)) continue;
            if (next < end) return edit_rec(a, v->kids[i + 1], next, end, how, val);
            if (how == JV_EDIT_REMOVE) {
                memmove(v->kids + i, v->kids + i + 2, sizeof(Jv *) * (v->nk - i - 2));
                v->nk -= 2;
            } else if (how == JV_EDIT_ARRAY) {
                return JV_NOARRAY;
            } else if (how != JV_EDIT_INSERT) {
                v->kids[i + 1] = val;
            }
            return JV_FOUND;
        }
        if (how == JV_EDIT_REPLACE || how == JV_EDIT_REMOVE) return JV_NOTFOUND;
        if (how == JV_EDIT_ARRAY && end[-1] != ']') return JV_NOARRAY;
        Jv *nv = NULL;
        JvRc rc = create_rest(a, next, end, how, val, &nv);
        if (rc != JV_FOUND) return rc;
        jv_push(a, v, key_node(a, &key));
        jv_push(a, v, nv);
        return JV_FOUND;
    }
    if (*p == '[') {
        if (v->t != JV_ARRAY) return JV_NOTFOUND;
        uint64_t ix;
        if (!index_step(p, end, v->nk, &ix, &next)) return JV_PATHERR;
        if (ix < v->nk) {
            if (next < end) return edit_rec(a, v->kids[ix], next, end, how, val);
            if (how == JV_EDIT_REMOVE) {
                memmove(v->kids + ix, v->kids + ix + 1, sizeof(Jv *) * (size_t)(v->nk - ix - 1));
                v->nk--;
            } else if (how == JV_EDIT_ARRAY) {
                jv_push(a, v, val);
                memmove(v->kids + ix + 1, v->kids + ix, sizeof(Jv *) * (size_t)(v->nk - 1 - ix));
                v->kids[ix] = val;
            } else if (how != JV_EDIT_INSERT) {
                v->kids[ix] = val;
            }
            return JV_FOUND;
        }
        if (ix != v->nk || how == JV_EDIT_REPLACE || how == JV_EDIT_REMOVE) return JV_NOTFOUND;
        Jv *nv = NULL;
        JvRc rc = create_rest(a, next, end, how, val, &nv);
        if (rc == JV_FOUND) jv_push(a, v, nv);
        return rc;
    }
    return JV_PATHERR;
}

JvRc jv_edit(Arena *a, Jv **root, const char *path, size_t n, JvEdit how, Jv *val) {
    if (!n || path[0] != '$') return JV_PATHERR;
    if (n == 1) {
        if (how == JV_EDIT_ARRAY) return JV_NOARRAY;
        if (how == JV_EDIT_REMOVE) *root = NULL;
        else if (how != JV_EDIT_INSERT) *root = val;
        return JV_FOUND;
    }
    return edit_rec(a, *root, path + 1, path + n, how, val);
}

/* ---- json_each / json_tree ---- */

/* Bytes of v in SQLite's binary JSON (for id/parent): a 1-9 byte header,
 * then the payload (numbers and strings as written in the input). */
static uint64_t hdr_size(uint64_t payload) {
    return payload <= 11 ? 1 : payload <= 0xff ? 2 : payload <= 0xffff ? 3 : payload <= 0xffffffffull ? 5 : 9;
}

static uint64_t payload_size(const Jv *v) {
    switch (v->t) {
    case JV_INT:
    case JV_REAL:
    case JV_TEXT: return v->raw_n;
    case JV_ARRAY:
    case JV_OBJECT: {
        uint64_t s = 0;
        for (uint32_t i = 0; i < v->nk; i++) {
            uint64_t p = payload_size(v->kids[i]);
            s += hdr_size(p) + p;
        }
        return s;
    }
    default: return 0;
    }
}

static uint64_t node_size(const Jv *v) {
    uint64_t p = payload_size(v);
    return hdr_size(p) + p;
}

typedef struct Walk {
    Arena *a;
    JvRowFn fn;
    void *ud;
    StrBuf full;
    bool tree;
} Walk;

/* ".key" (quoted unless it is a letter then letters/digits) or "[i]". */
static void put_step_key(StrBuf *sb, const Jv *k) {
    bool plain = k->n > 0 && ((k->s[0] | 0x20) >= 'a' && (k->s[0] | 0x20) <= 'z');
    for (uint32_t i = 1; plain && i < k->n; i++) {
        char c = k->s[i];
        plain = ((c | 0x20) >= 'a' && (c | 0x20) <= 'z') || (c >= '0' && c <= '9');
    }
    sb_putc(sb, '.');
    if (!plain) sb_putc(sb, '"');
    sb_append(sb, k->s, k->n);
    if (!plain) sb_putc(sb, '"');
}

/* The children of container v (its node at offset vid, its row id pid,
 * its path text in w->full): a row each, and for a tree everything below. */
static void walk_kids_at(Walk *w, const Jv *v, uint64_t vid, int64_t pid) {
    size_t me = w->full.len;
    uint64_t off = vid + hdr_size(payload_size(v));
    for (uint32_t i = 0; i < v->nk; i++) {
        const Jv *kid = v->kids[i];
        w->full.len = me;
        const Jv *val = kid;
        Value key;
        uint64_t at = off, node = off;
        if (v->t == JV_OBJECT) {
            val = v->kids[i + 1];
            put_step_key(&w->full, kid);
            key = jv_unescape(w->a, kid->s, kid->n);
            node = off + node_size(kid); /* the value sits after its label */
            off += node_size(kid) + node_size(val);
            i++;
        } else {
            sb_printf(&w->full, "[%u]", i);
            key = v_int(i);
            off += node_size(kid);
        }
        w->fn(w->ud, val, key, (int64_t)at, w->tree ? pid : -1, w->full.buf, w->full.len, w->full.buf, me);
        if (w->tree && (val->t == JV_ARRAY || val->t == JV_OBJECT)) walk_kids_at(w, val, node, (int64_t)at);
    }
    w->full.len = me;
}

void jv_each(Arena *a, const Jv *v, const char *path, size_t n, bool paths, JvRowFn fn, void *ud) {
    StrBuf full;
    sb_init(&full);
    if (paths) sb_append(&full, path, n);
    const uint32_t step = v->t == JV_OBJECT ? 2 : 1;
    for (uint32_t i = 0; i < v->nk; i += step) {
        const Jv *kid = v->kids[i], *val = v->kids[i + step - 1];
        full.len = paths ? n : 0;
        if (paths && step == 2) put_step_key(&full, kid);
        else if (paths) sb_printf(&full, "[%u]", i);
        fn(ud, val, step == 2 ? jv_unescape(a, kid->s, kid->n) : v_int(i), 0, -1, full.buf, full.len, full.buf, paths ? n : 0);
    }
    sb_free(&full);
}

/* SQLite's json_tree top row shows the path only up to the longest prefix
 * (cut before a '.' or '[') whose node has v as its first member, else "$",
 * and reads the key from the rest of the path text. */
static size_t tree_top_path(Arena *a, Jv *root, const char *path, size_t n, const Jv *v) {
    size_t k = n;
    while (k > 1) {
        k--;
        if (path[k] != '.' && path[k] != '[') continue;
        Jv *c;
        if (find_rec(a, root, path + 1, path + k, &c) != JV_FOUND) continue;
        bool obj = c->t == JV_OBJECT;
        if ((obj || c->t == JV_ARRAY) && c->nk > (obj ? 1u : 0u) && c->kids[obj ? 1 : 0] == v) break;
    }
    return k;
}

static Value tree_top_key(Arena *a, const char *path, size_t n, size_t j) {
    size_t m = n - j;
    if (n <= 1 || m == 0) return v_null();
    if (path[j] == '[') { /* the digits after '[' (sqlite3Atoi64) */
        const char *p = path + j + 1, *e = path + n;
        while (p < e && *p == ' ') p++;
        bool neg = p < e && *p == '-';
        if (p < e && (*p == '-' || *p == '+')) p++;
        uint64_t x = 0;
        for (; p < e && *p >= '0' && *p <= '9'; p++) x = x > UINT64_MAX / 10 ? UINT64_MAX : x * 10 + (uint64_t)(*p - '0');
        if (neg) return v_int(x > (uint64_t)INT64_MAX ? INT64_MIN : -(int64_t)x);
        return v_int(x > (uint64_t)INT64_MAX ? INT64_MAX : (int64_t)x);
    }
    if (m >= 3 && path[j + 1] == '"') return v_text(arena_strndup(a, path + j + 2, m - 3), m - 3);
    return v_text(arena_strndup(a, path + j + 1, m - 1), m - 1);
}

JvRc jv_walk(Arena *a, Jv *root, const char *path, size_t n, bool tree, JvRowFn fn, void *ud) {
    if (!n || path[0] != '$') return JV_PATHERR;
    /* find the start node and its offset */
    const char *p = path + 1, *end = path + n;
    Jv *v = root;
    uint64_t id = 0, vid = 0; /* the row's id (an object member's label) and the node's own offset */
    while (p < end) {
        const char *next;
        uint64_t off = vid + hdr_size(payload_size(v));
        if (*p == '.') {
            PathKey k;
            if (!key_step(a, p, end, &k, &next)) return JV_PATHERR;
            if (v->t != JV_OBJECT) return JV_NOTFOUND;
            Jv *f = NULL;
            for (uint32_t i = 0; i + 1 < v->nk; i += 2) {
                if (key_eq(v->kids[i], &k)) {
                    f = v->kids[i + 1];
                    id = off;
                    vid = off + node_size(v->kids[i]);
                    break;
                }
                off += node_size(v->kids[i]) + node_size(v->kids[i + 1]);
            }
            if (!f) return JV_NOTFOUND;
            v = f;
        } else if (*p == '[') {
            if (v->t != JV_ARRAY) return JV_NOTFOUND;
            uint64_t ix;
            if (!index_step(p, end, v->nk, &ix, &next)) return JV_PATHERR;
            if (ix >= v->nk) return JV_NOTFOUND;
            for (uint64_t i = 0; i < ix; i++) off += node_size(v->kids[i]);
            id = vid = off;
            v = v->kids[ix];
        } else {
            return JV_PATHERR;
        }
        p = next;
    }
    Walk w = {a, fn, ud, {0}, tree};
    sb_init(&w.full);
    sb_append(&w.full, path, n);
    bool container = v->t == JV_ARRAY || v->t == JV_OBJECT;
    if (tree) {
        /* the top row: key and path as SQLite derives them from the path text (up to 3.54) */
        size_t plen = tree_top_path(a, root, path, n, v);
        fn(ud, v, tree_top_key(a, path, n, plen), (int64_t)id, -1, path, n, path, plen);
        if (container) walk_kids_at(&w, v, vid, (int64_t)id);
    } else if (container) {
        walk_kids_at(&w, v, vid, -1);
    } else {
        fn(ud, v, v_null(), (int64_t)id, -1, path, n, path, n);
    }
    sb_free(&w.full);
    return JV_FOUND;
}
