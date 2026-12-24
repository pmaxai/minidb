/* Doubles as SQLite 3.52+ prints them (format_real, value.h), or with only
 * the digits that a reader needs (format_real_short: rows).
 *
 * Found out from what it prints (EXPERIMENTS.md, 2026-12-24): the first 18
 * or 19 digits are the 53 bits times a power of ten of 64 bits, cut off,
 * the product's last bit rounded. 17 of them are printed, unless the 15th
 * and 16th are 99, or the 14th to 16th 000: then the number may be a short
 * one, and what is before them is printed (one up after 99) if it reads
 * back as the same double. So 0.1 + 0.2 is 0.30000000000000004, 0.3 is 0.3
 * and 172 / 21.0 is 8.1904761904761898, although 8.19047619047619 reads
 * back, too. From 1e17 on, 14th and 15th 00 are enough (this matters just
 * above powers of two that begin with a 9: 9.136e+279 has digits
 * 9136000000000000999). tools/realtext.py compares. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pow10_tab.h"
#include "value.h"

typedef unsigned __int128 u128;

/* The digits to print, d (no zeros at the end), and the first one's power
 * of ten. */
typedef struct Digits {
    char d[24];
    int n, exp10;
} Digits;

static const uint64_t tens[20] = {1ull, 10ull, 100ull, 1000ull, 10000ull, 100000ull, 1000000ull, 10000000ull, 100000000ull, 1000000000ull,
                                  10000000000ull, 100000000000ull, 1000000000000ull, 10000000000000ull, 100000000000000ull,
                                  1000000000000000ull, 10000000000000000ull, 100000000000000000ull, 1000000000000000000ull,
                                  10000000000000000000ull};

/* The first 18 or 19 digits of r > 0; r is about that times 10^-*p. */
static uint64_t first_digits(double r, int *p) {
    uint64_t m;
    memcpy(&m, &r, sizeof m);
    int e = (int)(m >> 52); /* r = m * 2^e with m's highest bit set */
    if (e) {
        m = m << 11 | 1ull << 63;
        e -= 1086;
    } else {
        const int up = __builtin_clzll(m);
        m <<= up;
        e = -1074 - up;
    }
    *p = 17 - (((e + 63) * 78913) >> 18);              /* log10(2) * 2^18 */
    const int down = -e - ((*p * 108853) >> 15) - 2;  /* log2(10) * 2^15 */
    const uint64_t h = (uint64_t)((u128)m * pow10_top[*p - POW10_FIRST] >> 64) >> down;
    return h / 2 + h % 2;
}

/* Is w * 10^q r, read as a decimal number? */
static bool reads_back(uint64_t w, int q, double r) {
    double d;
    if (decimal_fast(w, q, &d)) return d == r;
    char buf[48];
    snprintf(buf, sizeof buf, "%llue%d", (unsigned long long)w, q);
    return strtod(buf, NULL) == r;
}

/* v without its last `cut` digits, rounded. */
static uint64_t shorter(uint64_t v, int cut) { return v / tens[cut] + (v / tens[cut - 1] % 10 >= 5); }

static void digits_of(double r, bool brief, Digits *o) {
    int p;
    const uint64_t v = first_digits(r, &p);
    const int all = v >= tens[18] ? 19 : 18;
    const uint64_t sixteen = v / tens[all - 16];
    uint64_t w = 0;
    int cut = 0; /* digits left out of w */
    if (sixteen % 100 == 99) w = sixteen / 10 + 1, cut = all - 15;
    else if (sixteen % 1000 == 0 || (sixteen % 1000 < 10 && all - p > 17)) w = sixteen / 1000, cut = all - 13;
    if (!cut || !reads_back(w, cut - p, r)) {
        cut = all - 17;
        w = shorter(v, cut);
        for (int more = brief ? 2 : 0; more; more--) {
            const uint64_t few = shorter(v, cut + more);
            if (!reads_back(few, cut + more - p, r)) continue;
            w = few, cut += more;
            break;
        }
    }
    while (w % 10 == 0) w /= 10, cut++;
    int n = 1;
    while (n < 20 && w >= tens[n]) n++;
    o->n = n;
    o->exp10 = n - 1 + cut - p;
    for (int i = n; i-- > 0; w /= 10) o->d[i] = (char)('0' + w % 10);
}

static void put_real(StrBuf *sb, double r, bool brief) {
    if (isnan(r)) {
        sb_puts(sb, "NaN");
        return;
    }
    if (isinf(r)) {
        sb_puts(sb, r < 0 ? "-Inf" : "Inf");
        return;
    }
    if (r == 0) {
        sb_puts(sb, "0.0");
        return;
    }
    Digits x;
    digits_of(fabs(r), brief, &x);
    const int nd = x.n, exp10 = x.exp10;
    char out[64];
    int n = 0;
    if (r < 0) out[n++] = '-';
    if (exp10 < -4 || exp10 >= 17) {
        out[n++] = x.d[0];
        out[n++] = '.';
        if (nd > 1) memcpy(out + n, x.d + 1, (size_t)nd - 1), n += nd - 1;
        else out[n++] = '0';
        n += snprintf(out + n, sizeof out - (size_t)n, "e%c%02d", exp10 < 0 ? '-' : '+', exp10 < 0 ? -exp10 : exp10);
    } else if (exp10 < 0) {
        out[n++] = '0';
        out[n++] = '.';
        for (int i = 0; i < -exp10 - 1; i++) out[n++] = '0';
        memcpy(out + n, x.d, (size_t)nd), n += nd;
    } else {
        const int whole = exp10 + 1;
        for (int i = 0; i < whole; i++) out[n++] = i < nd ? x.d[i] : '0';
        out[n++] = '.';
        if (nd > whole) memcpy(out + n, x.d + whole, (size_t)(nd - whole)), n += nd - whole;
        else out[n++] = '0';
    }
    sb_append(sb, out, (size_t)n);
}

void format_real(StrBuf *sb, double r) { put_real(sb, r, false); }
void format_real_short(StrBuf *sb, double r) { put_real(sb, r, true); }
