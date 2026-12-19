#include "textutil.h"

uint32_t utf8_next(const char *str, size_t n, size_t *i) {
    const unsigned char *s = (const unsigned char *)str;
    unsigned char c = s[*i];
    int len = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 0;
    if (len <= 1 || *i + (size_t)len > n) {
        (*i)++;
        return c;
    }
    uint32_t cp = c & (0x7F >> len);
    for (int k = 1; k < len; k++) {
        unsigned char cc = s[*i + (size_t)k];
        if ((cc & 0xC0) != 0x80) {
            (*i)++;
            return c;
        }
        cp = cp << 6 | (cc & 0x3F);
    }
    *i += (size_t)len;
    return cp;
}

size_t utf8_length(const char *s, size_t n) {
    size_t count = 0;
    for (size_t i = 0; i < n;) {
        utf8_next(s, n, &i);
        count++;
    }
    return count;
}

size_t utf8_offset(const char *s, size_t n, size_t cp) {
    if (n <= cp) return n; /* (every character takes at least one byte) */
    size_t i = 0;
    while (cp > 0 && i < n) {
        utf8_next(s, n, &i);
        cp--;
    }
    return i;
}

static uint32_t fold(uint32_t c) { return (c >= 'A' && c <= 'Z') ? c + 32 : c; }

/* Iterative matcher with backtracking to the last '%' (linear-ish, no recursion). */
bool like_match(const char *pat, size_t pn, const char *s, size_t sn, uint32_t esc) {
    size_t p = 0, i = 0;
    size_t star_p = (size_t)-1, star_i = 0;
    while (i < sn) {
        if (p < pn) {
            size_t q = p;
            uint32_t pc = utf8_next(pat, pn, &q);
            if (pc == '%' && pc != esc) {
                star_p = q;
                star_i = i;
                p = q;
                continue;
            }
            size_t j = i;
            uint32_t sc = utf8_next(s, sn, &j);
            if (pc == '_' && pc != esc) {
                p = q;
                i = j;
                continue;
            }
            if (esc && pc == esc && q < pn) pc = utf8_next(pat, pn, &q);
            if (fold(pc) == fold(sc)) {
                p = q;
                i = j;
                continue;
            }
        }
        if (star_p == (size_t)-1) return false;
        utf8_next(s, sn, &star_i);
        i = star_i;
        p = star_p;
    }
    while (p < pn) {
        size_t q = p;
        uint32_t pc = utf8_next(pat, pn, &q);
        if (pc != '%' || pc == esc) return false;
        p = q;
    }
    return true;
}

/* Matches a [...] class at pat[*p] (just after '['); advances *p past ']'. */
static bool glob_class(const char *pat, size_t pn, size_t *p, uint32_t c) {
    bool neg = false, hit = false;
    if (*p < pn && pat[*p] == '^') {
        neg = true;
        (*p)++;
    }
    bool first = true;
    while (*p < pn && (pat[*p] != ']' || first)) {
        first = false;
        uint32_t lo = utf8_next(pat, pn, p);
        uint32_t hi = lo;
        if (*p + 1 < pn && pat[*p] == '-' && pat[*p + 1] != ']') {
            (*p)++;
            hi = utf8_next(pat, pn, p);
        }
        if (c >= lo && c <= hi) hit = true;
    }
    if (*p < pn) (*p)++; /* ']' */
    return hit != neg;
}

bool glob_match(const char *pat, size_t pn, const char *s, size_t sn) {
    size_t p = 0, i = 0;
    size_t star_p = (size_t)-1, star_i = 0;
    while (i < sn) {
        if (p < pn) {
            size_t q = p;
            uint32_t pc = utf8_next(pat, pn, &q);
            if (pc == '*') {
                star_p = q;
                star_i = i;
                p = q;
                continue;
            }
            size_t j = i;
            uint32_t sc = utf8_next(s, sn, &j);
            if (pc == '?') {
                p = q;
                i = j;
                continue;
            }
            if (pc == '[') {
                if (glob_class(pat, pn, &q, sc)) {
                    p = q;
                    i = j;
                    continue;
                }
            } else if (pc == sc) {
                p = q;
                i = j;
                continue;
            }
        }
        if (star_p == (size_t)-1) return false;
        utf8_next(s, sn, &star_i);
        i = star_i;
        p = star_p;
    }
    while (p < pn && pat[p] == '*') p++;
    return p == pn;
}
