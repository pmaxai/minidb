#include "textutil.h"

#include <string.h>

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

/* The end of the ASCII run at s[i], up to 7 bytes short: whole words. */
static size_t ascii_run(const char *s, size_t n, size_t i) {
    const uint64_t HIGH = 0x8080808080808080ULL;
    uint64_t w[4];
    for (; i + 32 <= n; i += 32) {
        memcpy(w, s + i, 32);
        if ((w[0] | w[1] | w[2] | w[3]) & HIGH) break;
    }
    for (; i + 8 <= n; i += 8) {
        memcpy(w, s + i, 8);
        if (w[0] & HIGH) break;
    }
    return i;
}

size_t utf8_length(const char *s, size_t n) {
    size_t count = 0;
    for (size_t i = 0; i < n;) {
        if ((unsigned char)s[i] < 0x80) {
            size_t to = ascii_run(s, n, i);
            count += to - i;
            i = to;
            for (; i < n && (unsigned char)s[i] < 0x80; i++) count++;
        } else {
            utf8_next(s, n, &i);
            count++;
        }
    }
    return count;
}

size_t utf8_offset(const char *s, size_t n, size_t cp) {
    if (n <= cp) return n; /* (every character takes at least one byte) */
    size_t i = ascii_run(s, cp, 0); /* (within the first cp bytes) */
    cp -= i;
    while (cp > 0 && i < n) {
        if ((unsigned char)s[i] < 0x80) i++; /* (short texts: no call per character) */
        else utf8_next(s, n, &i);
        cp--;
    }
    return i;
}

static uint32_t fold(uint32_t c) { return (c >= 'A' && c <= 'Z') ? c + 32 : c; }

/* ASCII bytes equal with letters folded (pattern side lower-cased by the caller's fold). */
static bool ascii_ieq(const char *p, const char *s, size_t n) {
    for (size_t i = 0; i < n; i++) {
        unsigned char x = (unsigned char)p[i], y = (unsigned char)s[i];
        if (fold(x) != fold(y)) return false;
    }
    return true;
}

static bool all_ascii(const char *s, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if ((unsigned char)s[i] >= 0x80) return false;
    }
    return true;
}

/* A pattern of ASCII characters without '_' whose '%' are only at its
 * ends (`abc`, `abc%`, `%abc`, `%abc%`), compared byte by byte: 1 or 0, -1
 * for any other pattern (or, where texts would be searched, a text with
 * other characters: their bytes are the general matcher's). */
static int like_simple(const char *pat, size_t pn, const char *s, size_t sn) {
    const bool lead = pn > 0 && pat[0] == '%', trail = pn > (size_t)lead && pat[pn - 1] == '%';
    const size_t a = lead, b = pn - trail;
    for (size_t i = a; i < b; i++) {
        unsigned char c = (unsigned char)pat[i];
        if (c >= 0x80 || c == '%' || c == '_') return -1;
    }
    const char *m = pat + a;
    const size_t k = b - a;
    if (!lead && !trail) return sn == k && ascii_ieq(m, s, k); /* (a byte >= 0x80 in s: no match either way) */
    if (!lead) return sn >= k && ascii_ieq(m, s, k);
    if (!all_ascii(s, sn)) return -1;
    if (!trail) return sn >= k && ascii_ieq(m, s + sn - k, k);
    for (size_t i = 0; i + k <= sn; i++) {
        if (ascii_ieq(m, s + i, k)) return 1;
    }
    return 0;
}

/* Iterative matcher with backtracking to the last '%' (linear-ish, no recursion). */
bool like_match(const char *pat, size_t pn, const char *s, size_t sn, uint32_t esc) {
    const int simple = esc ? -1 : like_simple(pat, pn, s, sn);
    if (simple >= 0) return simple;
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
