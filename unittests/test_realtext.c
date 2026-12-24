/* What format_real and format_real_short print reads back as the same
 * double, for all sizes and kinds of numbers, the short one with 15 to 17
 * digits at most, about as few as the C library needs. (That the digits are
 * SQLite's: tools/realtext.py.) */
#include "strbuf.h"
#include "value.h"

#include <float.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures = 0;

static uint64_t rng = 88172645463325252ULL;
static uint64_t next(void) {
    rng ^= rng << 13;
    rng ^= rng >> 7;
    rng ^= rng << 17;
    return rng;
}

static int digits(const char *s) { /* from the first that is not 0 to the last */
    int n = 0, zeros = 0;
    for (; *s && *s != 'e'; s++) {
        if (*s < '0' || *s > '9' || (*s == '0' && !n)) continue;
        n++;
        zeros = *s == '0' ? zeros + 1 : 0;
    }
    return n - zeros;
}

static void wrong(const char *what, double r, const char *got) {
    if (failures++ < 20) fprintf(stderr, "%s(%.25g) = %s\n", what, r, got);
}

static void check(double r) {
    if (isnan(r) || isinf(r) || r == 0) return;
    StrBuf sb = {0}, brief = {0};
    format_real(&sb, r);
    format_real_short(&brief, r);
    const char *s = sb_cstr(&sb), *b = sb_cstr(&brief);
    if (strtod(s, NULL) != r || digits(s) > 17) wrong("format_real", r, s);
    int most = 15;
    for (char c[40]; most < 17; most++) {
        snprintf(c, sizeof c, "%.*e", most - 1, r);
        if (strtod(c, NULL) == r) break;
    }
    /* (one more where the last digit left out is 5 and nothing: rounded the other way) */
    if (strtod(b, NULL) != r || digits(b) > most + 1 || digits(b) > digits(s)) wrong("format_real_short", r, b);
    if (!strpbrk(b, ".") || !strpbrk(s, ".")) wrong("no point", r, b);
    sb_free(&sb);
    sb_free(&brief);
}

static void around(double r) {
    double lo = r, hi = r;
    check(r);
    check(-r);
    for (int i = 0; i < 4; i++) {
        lo = nextafter(lo, 0);
        hi = nextafter(hi, INFINITY);
        check(lo);
        check(hi);
    }
}

int main(void) {
    const char *full = getenv("REALTEXT_ROUNDS"); /* (more for a change of the code) */
    const long rounds = full ? atol(full) : 200000;
    for (int e = -320; e < 309; e++) {
        char b[32];
        snprintf(b, sizeof b, "1e%d", e);
        around(strtod(b, NULL));
        snprintf(b, sizeof b, "9.99999999999999e%d", e);
        around(strtod(b, NULL));
        snprintf(b, sizeof b, "5e%d", e);
        around(strtod(b, NULL));
    }
    for (int e = -1074; e < 1024; e++) around(ldexp(1, e));
    for (long i = 0; i < rounds; i++) {
        double r;
        uint64_t x = next();
        memcpy(&r, &x, sizeof r); /* any double */
        check(r);
        const int e = (int)(next() % 70) - 45; /* the usual sizes */
        check(ldexp((double)(next() >> 11), e - 40));
        check((double)(next() % 100000000) / (double)(1 + next() % 1000)); /* quotients */
        check((double)(next() % 1000000) / 100.0); /* prices */
        check((double)(int64_t)(next() >> (next() % 60)) * 0.5);
        check(((double)(next() % 2000001) - 1000000) * 0.001);
    }
    if (failures) fprintf(stderr, "test_realtext: %d failures\n", failures);
    return failures ? 1 : 0;
}
