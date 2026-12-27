/* parse_double must give bit-for-bit what strtod gives, on random and
 * edge-case decimal strings (it has an exact 128-bit fast path), of numbers
 * with 0 in the place of the digits that SQLite does not read: those behind
 * the first ones that make (2^64 - 10) / 10 or more. */
#include "value.h"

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

/* s with those digits as zeros. */
static const char *as_read(const char *s, char *buf) {
    uint64_t w = 0;
    size_t i = 0;
    for (; s[i] && s[i] != 'e' && s[i] != 'E'; i++) {
        buf[i] = s[i];
        if (s[i] < '0' || s[i] > '9') continue;
        if (w >= 1844674407370955160ULL) buf[i] = '0';
        else w = w * 10 + (uint64_t)(s[i] - '0');
    }
    strcpy(buf + i, s + i);
    return buf;
}

static void check(const char *s) {
    size_t n = strlen(s);
    char zeros[128], *end;
    const char *read = as_read(s, zeros);
    double want = strtod(read, &end);
    double got = 12345;
    size_t used = parse_double(s, n, &got);
    if (used != (size_t)(end - read) || (used && memcmp(&got, &want, sizeof got) != 0)) {
        if (failures < 20) fprintf(stderr, "parse_double(\"%s\") = %.17g (%zu chars), strtod %.17g (%zu)\n", s, got, used, want, (size_t)(end - read));
        failures++;
    }
}

static void random_number(char *buf) {
    char *p = buf;
    uint64_t r = next();
    if (r & 1) *p++ = (r & 2) ? '-' : '+';
    int ni = (int)(next() % 22), nf = (int)(next() % 24);
    if (next() % 4 == 0) ni = (int)(next() % 3);
    for (int i = 0; i < ni; i++) *p++ = (char)('0' + next() % 10);
    if (nf || next() % 2) {
        *p++ = '.';
        for (int i = 0; i < nf; i++) *p++ = (char)('0' + (next() % 3 == 0 ? 0 : next() % 10));
    }
    if (next() % 3 == 0) {
        *p++ = next() % 2 ? 'e' : 'E';
        if (next() % 2) *p++ = next() % 2 ? '-' : '+';
        int ne = (int)(next() % 4);
        for (int i = 0; i < ne; i++) *p++ = (char)('0' + next() % 10);
    }
    *p = 0;
}

int main(void) {
    static const char *edge[] = {"0", "-0", "+0", "0.0", "-0.0", ".5", "5.", ".", "-", "+", "e5", ".e5", "1e", "1e+",
                                 "1e-", "1e5", "1E-5", "1.5e308", "1e309", "-1e400", "1e-400", "4.9e-324", "2.2250738585072014e-308",
                                 "9007199254740993", "9007199254740992.5", "18446744073709551615", "18446744073709551616",
                                 "0.1", "0.3", "1131.2857142857142", "123456789012345678901234567890",
                                 "0.000000000000000000001", "1.0000000000000000000000001", "100000000000000000000000",
                                 "9223372036854775808", "1e99999999999999999999", "1e-99999999999999999999",
                                 "0e99999999999", "2.5", "3.5", "0.30000000000000004", "1.7976931348623157e308",
                                 "8.98846567431158e307", "1x", "12abc", "1.2.3", "--1", "1-2"};
    for (size_t i = 0; i < sizeof edge / sizeof edge[0]; i++) check(edge[i]);
    char buf[128];
    for (int i = 0; i < 2000000; i++) {
        random_number(buf);
        check(buf);
    }
    /* halfway cases between neighbouring doubles: the hard ones */
    for (int i = 0; i < 200000; i++) {
        double x = (double)(next() >> 11) * pow(10.0, (double)((int)(next() % 30) - 20));
        double y = nextafter(x, INFINITY);
        snprintf(buf, sizeof buf, "%.25g", x / 2 + y / 2);
        check(buf);
        snprintf(buf, sizeof buf, "%.17g", x);
        check(buf);
    }
    if (failures) {
        fprintf(stderr, "%d failures\n", failures);
        return 1;
    }
    return 0;
}
