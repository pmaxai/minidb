/* One value of a JSON text: see jsonskim.h. */
#include "jsonskim.h"

#include <string.h>

typedef struct Skim {
    const char *p, *end;
    const SkimStep *step;
    int nsteps, depth;
    Jv *out;
    bool found;
} Skim;

enum { DEEPEST = 1000 }; /* (as jv_parse) */

/* What a byte is in a string: 1 goes on, 0 ends it or needs a look. */
static const unsigned char goes_on[256] = {
#define G16 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    1, 1, 0 /* " */, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, G16, G16,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0 /* \ */, 1, 1, 1, G16, G16,
    G16, G16, G16, G16, G16, G16, G16, G16
#undef G16
};

static inline void blanks(Skim *k) {
    while (k->p < k->end && (*k->p == ' ' || *k->p == '\n' || *k->p == '\t' || *k->p == '\r')) k->p++;
}

static bool hex(char c) { return (c >= '0' && c <= '9') || ((c | 32) >= 'a' && (c | 32) <= 'f'); }

/* The string whose opening quote is at p: *s, *n its content as written. */
static bool string(Skim *k, const char **s, size_t *n, bool *escapes) {
    const char *p = k->p + 1, *end = k->end;
    *s = p;
    *escapes = false;
    for (;;) {
        /* (long texts: eight bytes at a time that are no quote, backslash or control character) */
        while (end - p >= 8) {
            uint64_t x;
            memcpy(&x, p, 8);
            const uint64_t ones = 0x0101010101010101ull, high = 0x8080808080808080ull;
            const uint64_t q = x ^ (ones * '"'), b = x ^ (ones * '\\');
            if (((q - ones) & ~q & high) | ((b - ones) & ~b & high) | ((x - ones * 0x20) & ~x & high)) break;
            p += 8;
        }
        while (p < end && goes_on[(unsigned char)*p]) p++;
        if (p >= end) return false;
        if (*p == '"') break;
        if (*p != '\\' || p + 1 >= end) return false;
        *escapes = true;
        const char e = p[1];
        if (e == 'u') {
            if (end - p < 6 || !hex(p[2]) || !hex(p[3]) || !hex(p[4]) || !hex(p[5])) return false;
            p += 6;
        } else if (e == '"' || e == '\\' || e == '/' || e == 'b' || e == 'f' || e == 'n' || e == 'r' || e == 't') {
            p += 2;
        } else {
            return false;
        }
    }
    *n = (size_t)(p - *s);
    k->p = p + 1;
    return true;
}

static bool digit(const Skim *k) { return k->p < k->end && *k->p >= '0' && *k->p <= '9'; }

static bool number(Skim *k, bool *real) {
    *real = false;
    if (*k->p == '-') k->p++;
    if (!digit(k)) return false;
    if (*k->p == '0') k->p++;
    else while (digit(k)) k->p++;
    if (digit(k)) return false; /* (leading zeros) */
    if (k->p < k->end && *k->p == '.') {
        k->p++;
        if (!digit(k)) return false;
        while (digit(k)) k->p++;
        *real = true;
    }
    if (k->p < k->end && (*k->p | 32) == 'e') {
        k->p++;
        if (k->p < k->end && (*k->p == '+' || *k->p == '-')) k->p++;
        if (!digit(k)) return false;
        while (digit(k)) k->p++;
        *real = true;
    }
    return true;
}

static bool word(Skim *k, const char *w, size_t n) {
    if ((size_t)(k->end - k->p) < n || memcmp(k->p, w, n) != 0) return false;
    k->p += n;
    return true;
}

/* The value at p; at: the steps taken to it (-1: it is not on the way). */
static bool value(Skim *k, int at) {
    if (k->p >= k->end || (++k->depth > DEEPEST && (*k->p == '{' || *k->p == '['))) return false;
    const char *from = k->p, *s = NULL;
    const bool here = at == k->nsteps && !k->found;
    const SkimStep *next = at >= 0 && at < k->nsteps && !k->found ? &k->step[at] : NULL;
    JvType t;
    size_t n = 0;
    bool x;
    switch (*k->p) {
    case '{':
        t = JV_OBJECT;
        k->p++;
        blanks(k);
        if (k->p < k->end && *k->p == '}') {
            k->p++;
            break;
        }
        for (;;) {
            blanks(k);
            if (k->p >= k->end || *k->p != '"' || !string(k, &s, &n, &x)) return false;
            bool on = false;
            if (next && next->key && !k->found) {
                on = n == next->n && memcmp(s, next->key, n) == 0;
                if (!on && x) return false; /* (it may be written otherwise) */
            }
            blanks(k);
            if (k->p >= k->end || *k->p != ':') return false;
            k->p++;
            blanks(k);
            if (!value(k, on ? at + 1 : -1)) return false;
            if (on) next = NULL; /* (the first of that name) */
            blanks(k);
            if (k->p >= k->end) return false;
            if (*k->p++ == ',') continue;
            if (k->p[-1] != '}') return false;
            break;
        }
        break;
    case '[':
        t = JV_ARRAY;
        k->p++;
        blanks(k);
        if (k->p < k->end && *k->p == ']') {
            k->p++;
            break;
        }
        for (size_t i = 0;; i++) {
            blanks(k);
            if (!value(k, next && !next->key && next->n == i ? at + 1 : -1)) return false;
            blanks(k);
            if (k->p >= k->end) return false;
            if (*k->p++ == ',') continue;
            if (k->p[-1] != ']') return false;
            break;
        }
        break;
    case '"':
        t = JV_TEXT;
        if (!string(k, &s, &n, &x)) return false;
        break;
    case 't':
        t = JV_TRUE;
        if (!word(k, "true", 4)) return false;
        break;
    case 'f':
        t = JV_FALSE;
        if (!word(k, "false", 5)) return false;
        break;
    case 'n':
        t = JV_NULL;
        if (!word(k, "null", 4)) return false;
        break;
    default:
        if (!number(k, &x)) return false;
        t = x ? JV_REAL : JV_INT;
    }
    if (here) {
        k->found = true;
        if (t != JV_TEXT) s = from, n = (size_t)(k->p - from);
        *k->out = (Jv){.t = t, .s = s, .n = (uint32_t)n, .raw_n = (uint32_t)n};
    }
    k->depth--;
    return true;
}

SkimRc json_skim(const char *s, size_t n, const SkimStep *step, int nsteps, Jv *out) {
    Skim k = {s, s + n, step, nsteps, 0, out, false};
    blanks(&k);
    if (!value(&k, 0)) return SKIM_UNSURE;
    blanks(&k);
    return k.p != k.end ? SKIM_UNSURE : k.found ? SKIM_FOUND : SKIM_NONE;
}

int json_skim_path(const char *path, size_t n, SkimStep *step) {
    const char *p = path, *end = path + n;
    int k = 0;
    if (!n || *p++ != '$') return -1;
    while (p < end) {
        if (k == SKIM_STEPS) return -1;
        if (*p == '.') {
            const char *q = ++p;
            if (p < end && *p == '"') {
                for (q = ++p; q < end && *q != '"'; q++) {
                    if (*q == '\\') return -1;
                }
                if (q >= end) return -1;
                step[k++] = (SkimStep){p, (size_t)(q - p)};
                p = q + 1;
                continue;
            }
            for (; q < end && *q != '.' && *q != '['; q++) {
                if (*q == '\\') return -1;
            }
            if (q == p) return -1;
            step[k++] = (SkimStep){p, (size_t)(q - p)};
            p = q;
        } else if (*p == '[') {
            size_t i = 0;
            const char *q = p + 1;
            while (q < end && *q >= '0' && *q <= '9' && q - p < 10) i = i * 10 + (size_t)(*q++ - '0');
            if (q == p + 1 || q >= end || *q != ']') return -1;
            step[k++] = (SkimStep){NULL, i};
            p = q + 1;
        } else {
            return -1;
        }
    }
    return k;
}
