/* format_real's exact 192-bit path must print what the C library's digits
 * give (15 digits if they read back, else 19 rounded twice). */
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

/* As format_real, by printf and strtod alone. */
static void reference(char *out, double r) {
    char buf[64], d[32];
    snprintf(buf, sizeof buf, "%.14e", fabs(r));
    bool use15 = strtod(buf, NULL) == fabs(r) && fabs(r) >= DBL_MIN;
    if (!use15) snprintf(buf, sizeof buf, "%.24e", fabs(r));
    int nd = 0;
    const char *p = buf;
    for (; *p != 'e'; p++) {
        if (*p != '.' && nd < 30) d[nd++] = *p;
    }
    int e = atoi(p + 1);
    if (!use15) {
        for (nd = 19; nd > 17; nd--) {
            if (d[nd - 1] < '5') continue;
            int j = nd - 2;
            while (j >= 0 && d[j] == '9') d[j--] = '0';
            if (j >= 0) d[j]++;
            else memmove(d + 1, d, (size_t)nd - 1), d[0] = '1', e++;
        }
    }
    while (nd > 1 && d[nd - 1] == '0') nd--;
    d[nd] = 0;
    char *o = out;
    if (r < 0) *o++ = '-';
    if (e < -4 || e >= 17) {
        sprintf(o, "%c.%se%c%02d", d[0], nd > 1 ? d + 1 : "0", e < 0 ? '-' : '+', abs(e));
    } else if (e < 0) {
        sprintf(o, "0.%.*s%s", -e - 1, "0000", d);
    } else {
        for (int i = 0; i <= e; i++) *o++ = i < nd ? d[i] : '0';
        sprintf(o, ".%s", nd > e + 1 ? d + e + 1 : "0");
    }
}

static void check(double r) {
    if (isnan(r) || isinf(r) || r == 0) return;
    char want[96];
    reference(want, r);
    StrBuf sb = {0};
    format_real(&sb, r);
    if (strcmp(sb_cstr(&sb), want) != 0) {
        if (failures < 20) fprintf(stderr, "format_real(%.25g) = %s, want %s\n", r, sb_cstr(&sb), want);
        failures++;
    }
    sb_free(&sb);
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
