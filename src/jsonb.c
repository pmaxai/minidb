/* SQLite's binary JSON, JSONB (jsonv.h). Every element is a header, then its
 * payload. The header's first byte has the type in its low half and the
 * payload's size in the high one, up to 11; 12, 13, 14 and 15 there: the size
 * is in the next 1, 2, 4 or 8 bytes (big end first). The payload of an array
 * is its elements, that of an object labels and values in turn, that of a
 * number or text its JSON text. */
#include "jsonv.h"

#include <string.h>

typedef enum {
    B_NULL, B_TRUE, B_FALSE, B_INT, B_INT5, B_REAL, B_REAL5, B_TEXT /* no escapes */, B_TEXTJ /* JSON's */, B_TEXT5 /* JSON5's */,
    B_RAW /* text as it is */, B_ARRAY, B_OBJECT
} BType;

enum { MOST_LEVELS = 1000 };

/* ---- writing ---- */

static void put_element(StrBuf *sb, BType t, const char *p, size_t n) {
    if (n <= 11) {
        sb_putc(sb, (char)(n << 4 | t));
    } else {
        const int bytes = n <= 0xff ? 1 : n <= 0xffff ? 2 : 4;
        sb_putc(sb, (char)((bytes == 1 ? 12 : bytes == 2 ? 13 : 14) << 4 | t));
        for (int i = bytes - 1; i >= 0; i--) sb_putc(sb, (char)(n >> (8 * i) & 0xff));
    }
    if (n) sb_append(sb, p, n);
}

void jsonb_write(StrBuf *sb, const Jv *v) {
    const char *s = v->raw ? v->raw : v->s;
    const size_t n = v->raw ? v->raw_n : v->n;
    switch (v->t) {
    case JV_NULL: put_element(sb, B_NULL, NULL, 0); return;
    case JV_TRUE: put_element(sb, B_TRUE, NULL, 0); return;
    case JV_FALSE: put_element(sb, B_FALSE, NULL, 0); return;
    case JV_INT: put_element(sb, v->raw ? B_INT5 : B_INT, s, n); return;
    case JV_REAL: put_element(sb, !v->raw ? B_REAL : n > 1 && (s[1] | 0x20) == 'x' ? B_INT5 : B_REAL5, s, n); return;
    case JV_TEXT: put_element(sb, v->raw ? B_TEXT5 : memchr(s, '\\', n) ? B_TEXTJ : B_TEXT, s, n); return;
    case JV_ARRAY:
    case JV_OBJECT: break;
    }
    StrBuf in;
    sb_init(&in);
    for (uint32_t i = 0; i < v->nk; i++) jsonb_write(&in, v->kids[i]);
    put_element(sb, v->t == JV_ARRAY ? B_ARRAY : B_OBJECT, in.buf, in.len);
    sb_free(&in);
}

/* ---- reading ---- */

/* The header at p: the header's size (0: none fits) and the payload's. */
static size_t header(const unsigned char *p, size_t n, uint64_t *payload) {
    if (!n || (p[0] & 15) > B_OBJECT) return 0;
    const unsigned size = p[0] >> 4;
    const size_t bytes = size <= 11 ? 0 : (size_t)1 << (size - 12);
    if (n < 1 + bytes) return 0;
    *payload = bytes ? 0 : size;
    for (size_t i = 0; i < bytes; i++) *payload = *payload << 8 | p[1 + i];
    return *payload <= n - 1 - bytes ? 1 + bytes : 0;
}

typedef struct BRead {
    Arena *a;
    const unsigned char *p;
    size_t at;    /* where the first problem is */
    bool strict;  /* texts and numbers must be what their type says */
} BRead;

static bool all_digits(const char *s, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (s[i] < '0' || s[i] > '9') return false;
    }
    return n > 0;
}

/* What the JSON text s is, if it is one value of type t. */
static Jv *parsed(BRead *r, const char *s, size_t n, JvType t, bool json5) {
    bool was5 = false;
    if (n && ((unsigned char)s[0] <= ' ' || (unsigned char)s[n - 1] <= ' ')) return NULL; /* (spaces around it) */
    Jv *v = jv_parse(r->a, s, n, &was5);
    return v && v->t == t && (json5 || !was5) ? v : NULL;
}

/* A text element's node: v->s with its escapes as JSON has them. */
static Jv *text_node(BRead *r, BType t, const char *s, size_t n) {
    bool plain = true;
    for (size_t i = 0; i < n && plain; i++) plain = (unsigned char)s[i] >= 0x20 && s[i] != '"' && s[i] != '\\';
    if (t == B_RAW || (t == B_TEXT && !plain && !r->strict)) {
        StrBuf sb;
        sb_init(&sb);
        jv_escape(&sb, s, n);
        Jv *v = jv_new(r->a, JV_TEXT);
        v->s = arena_strndup(r->a, sb.buf ? sb.buf : "", sb.len);
        v->n = (uint32_t)sb.len;
        sb_free(&sb);
        return v;
    }
    if (plain) {
        Jv *v = jv_new(r->a, JV_TEXT);
        v->s = s, v->n = (uint32_t)n;
        return v;
    }
    if (t == B_TEXT) return NULL;
    char *quoted = arena_alloc_raw(r->a, 2 * n + 3); /* as a JSON text */
    size_t at = 0;
    quoted[at++] = '"';
    for (size_t i = 0; i < n; i++) {
        if (s[i] == '"' && t == B_TEXT5) quoted[at++] = '\\'; /* (from a '…', where it stood alone) */
        quoted[at++] = s[i];
        if (s[i] == '\\' && i + 1 < n) {
            i++;
            quoted[at++] = !s[i] && r->strict ? 'n' : s[i]; /* (a zero byte counts as an escape to json_valid(x, 8), as in SQLite; no value is made of it) */
        }
    }
    quoted[at++] = '"';
    Jv *v = parsed(r, quoted, at, JV_TEXT, t == B_TEXT5);
    if (v && t == B_TEXT5) v->raw = s;
    return v;
}

static Jv *element(BRead *r, const unsigned char *p, size_t n, size_t *used, int depth) {
    uint64_t size = 0;
    const size_t head = header(p, n, &size), at = (size_t)(p - r->p);
    r->at = at + 1;
    if (!head || depth > MOST_LEVELS) return NULL;
    const BType t = (BType)(p[0] & 15);
    const char *s = (const char *)p + head;
    *used = head + (size_t)size;
    Jv *v = NULL;
    switch (t) {
    case B_NULL:
    case B_TRUE:
    case B_FALSE: v = size ? NULL : jv_new(r->a, t == B_NULL ? JV_NULL : t == B_TRUE ? JV_TRUE : JV_FALSE); break;
    case B_INT:
    case B_INT5: {
        const size_t sign = size && s[0] == '-';
        if (t == B_INT && !(size - sign < 40 && all_digits(s + sign, (size_t)size - sign))) break;
        if (t == B_INT5 && r->strict && !(size > sign + 1 && (s[sign + 1] | 0x20) == 'x')) break;
        v = parsed(r, s, (size_t)size, JV_INT, t == B_INT5);
        if (!v && t == B_INT5) v = parsed(r, s, (size_t)size, JV_REAL, true); /* (a large hex number) */
        break;
    }
    case B_REAL:
    case B_REAL5:
        v = parsed(r, s, (size_t)size, JV_REAL, t == B_REAL5);
        if (!v && !r->strict) v = parsed(r, s, (size_t)size, JV_INT, false);
        break;
    case B_TEXT:
    case B_TEXTJ:
    case B_TEXT5:
    case B_RAW: v = text_node(r, t, s, (size_t)size); break;
    case B_ARRAY:
    case B_OBJECT:
        v = jv_new(r->a, t == B_ARRAY ? JV_ARRAY : JV_OBJECT);
        for (size_t i = 0; i < size;) {
            size_t one = 0;
            Jv *kid = element(r, (const unsigned char *)s + i, (size_t)size - i, &one, depth + 1);
            if (!kid) return NULL;
            r->at = at + head + i + 1;
            if (t == B_OBJECT && v->nk % 2 == 0 && kid->t != JV_TEXT) return NULL;
            jv_push(r->a, v, kid);
            i += one;
        }
        r->at = at + *used + 1;
        if (t == B_OBJECT && v->nk % 2) return NULL;
        break;
    }
    if (!v) r->at = at + 1 + (size > 0);
    else if (t != B_ARRAY && t != B_OBJECT) v->raw_n = (uint32_t)size;
    return v;
}

static Jv *whole(BRead *r, size_t n) {
    size_t used = 0;
    Jv *v = element(r, r->p, n, &used, 0);
    if (v && used != n) r->at = used + 1;
    return v && used == n ? v : NULL;
}

Jv *jsonb_read(Arena *a, const void *p, size_t n) { return whole(&(BRead){.a = a, .p = p}, n); }

size_t jsonb_error(Arena *a, const void *p, size_t n) {
    BRead r = {.a = a, .p = p, .strict = true};
    return whole(&r, n) ? 0 : r.at;
}

bool jsonb_looks(const void *blob, size_t n) {
    const unsigned char *p = blob;
    uint64_t size = 0;
    const size_t head = header(p, n, &size);
    if (!head || head + size != n || ((p[0] & 15) <= B_FALSE && size)) return false;
    if (size > 7 || (p[0] != '{' && p[0] != '[' && !(p[0] >= '0' && p[0] <= '9'))) return true;
    Arena a; /* (short: may be meant as text, which was read from blobs before there was JSONB) */
    arena_init(&a, 1024);
    const bool ok = jsonb_error(&a, blob, n) == 0;
    arena_free(&a);
    return ok;
}
