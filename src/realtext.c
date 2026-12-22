/* Doubles as SQLite 3.52+ prints them: format_real (value.h).
 *
 * 15 significant digits if they read back as r, else 17. Its 17 digits
 * come from rounding the first 19 digits of the exact value one place at a
 * time (19 -> 18 -> 17), which differs from one correct rounding when the
 * 18th digit is a 4 that the 19th rounds up (1/3.0 ->
 * 0.33333333333333332); checked with tools/realtext.py. */
#include <float.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "value.h"

typedef unsigned __int128 u128;

/* The digits to print, d (no zeros at the end), and the first one's power
 * of ten. */
typedef struct Digits {
    char d[32];
    int n, exp10;
} Digits;

/* By the C library, for any r. */
static void digits_slow(double r, Digits *o) {
    char buf[64];
    snprintf(buf, sizeof buf, "%.14e", r);
    /* subnormals: SQLite's check rejects 15 digits (~98% of them) */
    bool use15 = strtod(buf, NULL) == r && r >= DBL_MIN;
    if (!use15) snprintf(buf, sizeof buf, "%.24e", r); /* glibc: exact digits */
    /* buf = d[.ddd]e[+-]xx; collect the digits and the exponent */
    int nd = 0;
    const char *p = buf;
    for (; *p && *p != 'e'; p++) {
        if (*p >= '0' && *p <= '9' && nd < 30) o->d[nd++] = *p;
    }
    int exp10 = atoi(p + 1);
    if (!use15) {
        if (nd > 19) nd = 19;
        for (; nd > 17; nd--) {
            if (o->d[nd - 1] < '5') continue;
            int j = nd - 2;
            while (j >= 0 && o->d[j] == '9') o->d[j--] = '0';
            if (j >= 0) {
                o->d[j]++;
            } else { /* 99…9 rounds up to 100…0 */
                memmove(o->d + 1, o->d, (size_t)nd - 1);
                o->d[0] = '1';
                exp10++;
            }
        }
    }
    while (nd > 1 && o->d[nd - 1] == '0') nd--;
    o->n = nd;
    o->exp10 = exp10;
}

/* 5^i for i < 28 (in 64 bits), and 5^27 for the rest. */
static const uint64_t pow5[28] = {
    1ull, 5ull, 25ull, 125ull, 625ull, 3125ull, 15625ull, 78125ull, 390625ull, 1953125ull, 9765625ull, 48828125ull, 244140625ull,
    1220703125ull, 6103515625ull, 30517578125ull, 152587890625ull, 762939453125ull, 3814697265625ull, 19073486328125ull,
    95367431640625ull, 476837158203125ull, 2384185791015625ull, 11920928955078125ull, 59604644775390625ull,
    298023223876953125ull, 1490116119384765625ull, 7450580596923828125ull};

/* r = m * 2^e with 10^exp10 <= r < 10^(exp10 + 1) and exp10 from -36 to 14:
 * m * 5^s (s = 18 - exp10 <= 54) fits in three words, so the first 19
 * digits of r's exact value and what follows them are exact. False in the
 * few cases that need more care than that. */
static bool digits_fast(double r, Digits *o) {
    uint64_t bits;
    memcpy(&bits, &r, sizeof bits);
    const uint64_t m = (bits & 0xfffffffffffffull) | (1ull << 52);
    const int e = (int)(bits >> 52) - 1075;
    /* log10(2) = 0.30103: the power of ten, or one too small */
    int exp10 = (int)(((int64_t)(e + 52) * 1292913986) >> 32);
    if (exp10 < -37 || exp10 > 14 || m == 1ull << 52) return false; /* (a power of two: its neighbours are not equally far) */
    uint64_t t = 0, frac = 0;
    bool more = false; /* anything below frac */
    for (int again = 0;; again++) {
        const int s = 18 - exp10;
        if (s > 54) return false;
        /* p = m * 5^s, as p2:p1:p0 */
        const u128 a = (u128)m * pow5[s > 27 ? 27 : s];
        uint64_t p0 = (uint64_t)a, p1 = (uint64_t)(a >> 64), p2 = 0;
        if (s > 27) {
            const u128 lo = (u128)p0 * pow5[s - 27], hi = (u128)p1 * pow5[s - 27] + (uint64_t)(lo >> 64);
            p0 = (uint64_t)lo, p1 = (uint64_t)hi, p2 = (uint64_t)(hi >> 64);
        }
        /* t.frac = p * 2^(e + s): below 10^19 or so, hence a shift to the right */
        const int down = -(e + s);
        if (down <= 0 || down >= 192) return false;
        uint64_t w[5] = {0, p0, p1, p2, 0}; /* (one word below the point) */
        const int words = down / 64, sh = down % 64;
        uint64_t x[2];
        for (int k = 0; k < 2; k++) {
            const int at = words + k; /* frac: from bit down - 64 on */
            const uint64_t lo = at < 5 ? w[at] : 0, hi = at + 1 < 5 ? w[at + 1] : 0;
            x[k] = sh ? lo >> sh | hi << (64 - sh) : lo;
        }
        frac = x[0], t = x[1];
        more = false;
        for (int k = 1; k < words && k < 5; k++) more = more || w[k];
        if (sh && words >= 1 && words < 5) more = more || (w[words] & ((1ull << sh) - 1));
        const uint64_t top = words + 2 < 5 ? w[words + 2] : 0;
        if ((sh ? top >> sh : top) || t >= 10000000000000000000ull) { /* 20 digits: the power was one too small */
            if (again) return false;
            exp10++;
            continue;
        }
        break;
    }
    if (t < 1000000000000000000ull) return false;
    if (frac >= UINT64_MAX - UINT64_MAX / 1000000) return false; /* (…999999: %.24e rounds up) */
    /* 15 digits: correctly rounded, ties to even */
    uint64_t d = t / 10000;
    const uint64_t rest = t % 10000;
    if (rest > 5000 || (rest == 5000 && (frac || more || (d & 1)))) d++;
    /* they read back as r if they are less than half a step of r away: a
     * step is r / m, or t / m in units of the 19th digit */
    const double off = rest > 5000 || (rest == 5000 && d * 10000 > t) ? (double)(10000 - rest) - (double)frac * 0x1p-64
                                                                     : (double)rest + (double)frac * 0x1p-64;
    const double half = (double)t / (double)(2 * m);
    int nd = 15;
    if (off > half - 1e-3 && off < half + 1e-3) return false;
    if (off >= half) {
        d = t / 10 + (t % 10 >= 5);
        d = d / 10 + (d % 10 >= 5);
        nd = 17;
    }
    if (d == (nd == 15 ? 1000000000000000ull : 100000000000000000ull)) d /= 10, exp10++;
    while (d % 10 == 0) d /= 10, nd--;
    for (int i = nd; i-- > 0; d /= 10) o->d[i] = (char)('0' + d % 10);
    o->n = nd;
    o->exp10 = exp10;
    return true;
}

void format_real(StrBuf *sb, double r) {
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
    const double a = fabs(r);
    if (!digits_fast(a, &x)) digits_slow(a, &x);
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
