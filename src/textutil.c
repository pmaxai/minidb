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

/* Is m[0..k), ASCII, somewhere in s, letters folded? Eight bytes at a time
 * are tested for its first character. (No byte of another character is an
 * ASCII one.) */
static bool ascii_ifind(const char *m, size_t k, const char *s, size_t n) {
    if (k > n) return false;
    if (!k) return true;
    const uint64_t ONES = 0x0101010101010101ULL, HIGH = 0x8080808080808080ULL;
    const unsigned char c = (unsigned char)fold((unsigned char)m[0]);
    const uint64_t first = c * ONES, lower = c >= 'a' && c <= 'z' ? 0x20 * ONES : 0;
    const size_t last = n - k; /* (the last place it can start at) */
    size_t i = 0;
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    for (; i <= last && i + 8 <= n; i += 8) {
        uint64_t w;
        memcpy(&w, s + i, 8);
        w = (w | lower) ^ first;
        for (uint64_t hit = (w - ONES) & ~w & HIGH; hit; hit &= hit - 1) { /* (a zero byte; those above it may be mistaken for one) */
            const size_t at = i + (size_t)__builtin_ctzll(hit) / 8;
            if (at <= last && ascii_ieq(m, s + at, k)) return true;
        }
    }
#endif
    for (; i <= last; i++) {
        if (ascii_ieq(m, s + i, k)) return true;
    }
    return false;
}

const char *bytes_find(const char *h, size_t hn, const char *needle, size_t n) {
    if (!n) return h;
    if (hn < n) return NULL;
    const char *end = h + (hn - n) + 1; /* (behind the last place where it can begin) */
    for (int tries = 0; h < end && (h = memchr(h, needle[0], (size_t)(end - h))) != NULL; h++) {
        if (memcmp(h + 1, needle + 1, n - 1) == 0) return h;
        if (++tries == 16) return memmem(h + 1, (size_t)(end - h) + n - 2, needle, n); /* (its first byte is a frequent one) */
    }
    return NULL;
}

bool like_plain(const char *pat, size_t pn, LikePlain *p) {
    p->exact = false;
    p->lead = pn > 0 && pat[0] == '%';
    p->trail = pn > (size_t)p->lead && pat[pn - 1] == '%';
    p->m = pat + p->lead;
    p->k = pn - p->lead - p->trail;
    for (size_t i = 0; i < p->k; i++) {
        const unsigned char c = (unsigned char)p->m[i];
        if (c >= 0x80 || c == '%' || c == '_') return false;
    }
    return true;
}

bool glob_plain(const char *pat, size_t pn, LikePlain *p) {
    p->exact = true;
    p->lead = pn > 0 && pat[0] == '*';
    p->trail = pn > (size_t)p->lead && pat[pn - 1] == '*';
    p->m = pat + p->lead;
    p->k = pn - p->lead - p->trail;
    for (size_t i = 0; i < p->k; i++) {
        const unsigned char c = (unsigned char)p->m[i];
        if (c >= 0x80 || c == '*' || c == '?' || c == '[') return false;
    }
    return true;
}

static bool exact_match(const LikePlain *p, const char *s, size_t n) {
    if (n < p->k) return false;
    if (p->lead && p->trail) return bytes_find(s, n, p->m, p->k) != NULL;
    if (p->lead) return !p->k || memcmp(p->m, s + n - p->k, p->k) == 0;
    return (p->trail || n == p->k) && (!p->k || memcmp(p->m, s, p->k) == 0);
}

bool like_plain_match(const LikePlain *p, const char *s, size_t n) {
    if (p->exact) return exact_match(p, s, n);
    if (p->lead && p->trail) return ascii_ifind(p->m, p->k, s, n);
    if (p->lead) return n >= p->k && ascii_ieq(p->m, s + n - p->k, p->k);
    return (p->trail ? n >= p->k : n == p->k) && ascii_ieq(p->m, s, p->k);
}

/* Iterative matcher with backtracking to the last '%' (linear-ish, no recursion). */
bool like_match(const char *pat, size_t pn, const char *s, size_t sn, uint32_t esc) {
    LikePlain plain;
    if (!esc && like_plain(pat, pn, &plain)) return like_plain_match(&plain, s, sn);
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
            if (esc && pc == esc) {
                if (q >= pn) return false; /* (nothing after it to stand for itself) */
                pc = utf8_next(pat, pn, &q);
            }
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
    LikePlain plain;
    if (glob_plain(pat, pn, &plain)) return exact_match(&plain, s, sn);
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
