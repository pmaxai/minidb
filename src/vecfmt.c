/* The numbers of a vector as decimal digits: see vecfmt.h. */
#include "vecfmt.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "methods.h"

typedef unsigned __int128 u128;

static const uint64_t ten[20] = {1ull,
                                 10ull,
                                 100ull,
                                 1000ull,
                                 10000ull,
                                 100000ull,
                                 1000000ull,
                                 10000000ull,
                                 100000000ull,
                                 1000000000ull,
                                 10000000000ull,
                                 100000000000ull,
                                 1000000000000ull,
                                 10000000000000ull,
                                 100000000000000ull,
                                 1000000000000000ull,
                                 10000000000000000ull,
                                 100000000000000000ull,
                                 1000000000000000000ull,
                                 10000000000000000000ull};

/* 10^p, p ≤ 38. */
static u128 pow10_128(int p) { return p < 20 ? (u128)ten[p] : (u128)ten[19] * ten[p - 19]; }

/* A float as decimal digits, exactly: it is (q + r / den) · 10^(k − 8), q of
 * nine digits. `gap` is the distance to the next float above in the units
 * of r (10^(k − 8) / den): what reads back as this float lies within half of
 * it, below a power of two (`narrow`) within a quarter on the lower side;
 * the edge itself reads back when the float's last bit is 0 (`even`). */
typedef struct Digits {
    uint32_t q;
    int k;
    u128 r, den, gap;
    bool even, narrow;
} Digits;

enum { E_LEAST = -96 }; /* below 2^(E_LEAST + 23), about 1.1e-22, the integers need more than 128 bits */

/* False: not covered (zero, subnormal, not finite, too small). */
static bool digits_of(uint32_t bits, Digits *d) {
    const int E = (int)(bits >> 23 & 255);
    const uint32_t M = bits & 0x7fffffu, m = M | 0x800000u;
    const int e = E - 150, b = E - 127; /* the number is m · 2^e, and at least 2^b */
    if (E == 0 || E == 255 || e < E_LEAST) return false;
    d->even = !(m & 1);
    d->narrow = M == 0;
    /* floor(b · log10(2)): k or k − 1 */
    int k = b >= 0 ? (b * 78913) >> 18 : -((-b * 78913 + ((1 << 18) - 1)) >> 18);
    for (;;) {
        u128 q;
        if (e < 0) {
            const int p = 8 - k; /* (k ≤ 7 below 2^24, k ≥ −22 from 2^−73 on) */
            if (p < 0 || p > 31) return false;
            const u128 num = (u128)m * pow10_128(p);
            d->den = (u128)1 << -e;
            q = num >> -e;
            d->r = num & (d->den - 1);
            d->gap = pow10_128(p);
        } else {
            const u128 v = (u128)m << e; /* (e ≤ 104) */
            if (k < 0 || k > 39) return false;
            if (k <= 8) {
                const u128 mul = pow10_128(8 - k);
                q = v * mul;
                d->r = 0;
                d->den = 1;
                d->gap = ((u128)1 << e) * mul;
            } else {
                d->den = pow10_128(k - 8);
                q = v / d->den;
                d->r = v % d->den;
                d->gap = (u128)1 << e;
            }
        }
        if (q >= ten[9]) k++;
        else if (q < ten[8]) k--; /* (not with this estimate) */
        else {
            d->q = (uint32_t)q;
            d->k = k;
            return true;
        }
    }
}

/* The first p digits (1 … 9), rounded as printf rounds: to the nearest,
 * halves to the even digit, on the exact number. *k: what the first of
 * them counts (one more than d's when the digits were all nines). */
static uint32_t rounded(const Digits *d, int p, int *k) {
    const uint32_t unit = (uint32_t)ten[9 - p];
    uint32_t a = d->q / unit;
    const uint32_t rest = d->q % unit;
    bool up;
    if (p == 9) {
        const u128 twice = d->r << 1;
        up = twice > d->den || (twice == d->den && (a & 1));
    } else {
        const uint32_t half = unit / 2;
        up = rest > half || (rest == half && (d->r != 0 || (a & 1)));
    }
    a += up;
    *k = d->k;
    if (a == ten[p]) {
        a = (uint32_t)ten[p - 1];
        ++*k;
    }
    return a;
}

/* Does the decimal s (in units of d's ninth digit) read back as the float?
 * 1 yes, 0 no, −1: so near the edge, and not on it, that the answer may
 * depend on strtod's own rounding to a double before the float (a double
 * is 2^29 times as fine; the caller asks strtod). */
static int reads_back(const Digits *d, uint64_t s) {
    const int64_t delta = (int64_t)s - (int64_t)d->q;
    if (delta > 64 || delta < -64) return 0; /* (half a gap is under 60 of these units) */
    const bool above = delta > 0 || (delta == 0 && d->r == 0);
    const u128 off = above ? (u128)(uint64_t)delta * d->den - d->r : (u128)(uint64_t)-delta * d->den + d->r;
    const u128 reach = off << (above || !d->narrow ? 1 : 2);
    const u128 margin = reach > d->gap ? reach - d->gap : d->gap - reach;
    if (margin == 0) return d->even; /* (halfway between two floats is a double exactly) */
    if (margin <= d->gap >> 20) return -1;
    return reach < d->gap;
}

/* The p digits a, of which the first counts 10^k, as "%.{p}g" writes them. */
static size_t put(char *buf, bool neg, uint32_t a, int p, int k) {
    char ds[10];
    int n = p;
    while (n > 1 && a % 10 == 0) { /* %g drops the zeros at the end */
        a /= 10;
        n--;
    }
    for (int i = n - 1; i >= 0; i--) {
        ds[i] = (char)('0' + a % 10);
        a /= 10;
    }
    char *o = buf;
    if (neg) *o++ = '-';
    if (k < -4 || k >= p) {
        const int x = k < 0 ? -k : k;
        *o++ = ds[0];
        if (n > 1) {
            *o++ = '.';
            memcpy(o, ds + 1, (size_t)(n - 1));
            o += n - 1;
        }
        *o++ = 'e';
        *o++ = k < 0 ? '-' : '+';
        *o++ = (char)('0' + x / 10);
        *o++ = (char)('0' + x % 10);
    } else if (k >= 0) {
        if (n > k + 1) {
            memcpy(o, ds, (size_t)(k + 1));
            o += k + 1;
            *o++ = '.';
            memcpy(o, ds + k + 1, (size_t)(n - k - 1));
            o += n - k - 1;
        } else {
            memcpy(o, ds, (size_t)n);
            o += n;
            for (int i = n; i < k + 1; i++) *o++ = '0';
        }
    } else {
        *o++ = '0';
        *o++ = '.';
        for (int i = 0; i < -k - 1; i++) *o++ = '0';
        memcpy(o, ds, (size_t)n);
        o += n;
    }
    return (size_t)(o - buf);
}

static size_t put_zero(char *buf, bool neg) {
    if (neg) buf[0] = '-';
    buf[neg] = '0';
    return (size_t)neg + 1;
}

size_t vecfmt_nine_digits(char *buf, float f) {
    uint32_t bits;
    memcpy(&bits, &f, sizeof bits);
    if (!(bits << 1)) return put_zero(buf, bits >> 31);
    Digits d;
    if (!digits_of(bits, &d)) return 0;
    int k;
    const uint32_t a = rounded(&d, 9, &k);
    return put(buf, bits >> 31, a, 9, k);
}

size_t vecfmt_short_digits(char *buf, float f) {
    uint32_t bits;
    memcpy(&bits, &f, sizeof bits);
    if (!(bits << 1)) return put_zero(buf, bits >> 31);
    Digits d;
    if (!digits_of(bits, &d)) return 0;
    /* with six digits or fewer the last three are zeros (or the number
     * above): too far for most floats, whose last three are not near 000 */
    const uint32_t last = d.q % 1000;
    for (int p = last > 64 && last < 936 ? 7 : 1; p <= 9; p++) {
        int k;
        const uint32_t a = rounded(&d, p, &k);
        const int ok = p == 9 ? 1 : reads_back(&d, k != d.k ? ten[9] : (uint64_t)a * ten[9 - p]);
        if (ok < 0) return 0;
        if (ok) return put(buf, bits >> 31, a, p, k);
    }
    return 0;
}

/* Method digits, unless MINIDB_VECTOR_TEXT=printf. */
static bool digits_on(void) {
    static int on = -1;
    int v = __atomic_load_n(&on, __ATOMIC_RELAXED);
    if (v < 0) {
        v = strcmp(default_method("vector_text"), "printf") != 0;
        __atomic_store_n(&on, v, __ATOMIC_RELAXED);
    }
    return v;
}

size_t vecfmt_nine(char *buf, float f) {
    const size_t n = digits_on() ? vecfmt_nine_digits(buf, f) : 0;
    if (n) {
        buf[n] = 0;
        return n;
    }
    return (size_t)snprintf(buf, VECFMT_MAX, "%.9g", (double)f);
}

size_t vecfmt_short(char *buf, float f) {
    const size_t n = digits_on() ? vecfmt_short_digits(buf, f) : 0;
    if (n) {
        buf[n] = 0;
        return n;
    }
    int len = 0;
    for (int p = 1; p <= 9; p++) {
        len = snprintf(buf, VECFMT_MAX, "%.*g", p, (double)f);
        if ((float)strtod(buf, NULL) == f) break;
    }
    return (size_t)len;
}

void vecfmt_row(StrBuf *sb, const float *v, uint32_t n) {
    sb_reserve(sb, (size_t)n * (VECFMT_MAX + 2));
    char *o = sb->buf + sb->len;
    for (uint32_t i = 0; i < n; i++) {
        if (i) {
            *o++ = ',';
            *o++ = ' ';
        }
        if (isnan(v[i]) || isinf(v[i])) {
            memcpy(o, "null", 4);
            o += 4;
        } else {
            o += vecfmt_nine(o, v[i]);
        }
    }
    *o = 0;
    sb->len = (size_t)(o - sb->buf);
}

void vecfmt_text(StrBuf *sb, const float *v, uint32_t n) {
    sb_reserve(sb, (size_t)n * (VECFMT_MAX + 1));
    char *o = sb->buf + sb->len;
    for (uint32_t i = 0; i < n; i++) {
        if (i) *o++ = ',';
        o += vecfmt_short(o, v[i]);
    }
    *o = 0;
    sb->len = (size_t)(o - sb->buf);
}
