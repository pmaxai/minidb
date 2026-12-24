/* vecfmt.c's digits must be the bytes printf gives: "%.9g" for a row, and
 * for a text the "%.{p}g" of the fewest digits p that read back (strtod,
 * then to float). Without arguments: the edges and random floats against
 * printf itself. `all [threads]` (tools/vecfmt_all.sh, an optimized build):
 * every one of the 2^32 floats; there the text form is checked by what
 * defines it (its digits are printf's, they read back, one digit fewer
 * does not), which takes a quarter of the time of printf's nine tries. */
#include "vecfmt.h"

#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures = 0;
static long long uncovered_short = 0, covered = 0; /* by the fewest digits, of the numbers in range */

static uint64_t rng = 88172645463325252ULL;
static uint64_t next(void) {
    rng ^= rng << 13;
    rng ^= rng >> 7;
    rng ^= rng << 17;
    return rng;
}

static float of_bits(uint32_t bits) {
    float f;
    memcpy(&f, &bits, sizeof f);
    return f;
}

static uint32_t bits_of(float f) {
    uint32_t bits;
    memcpy(&bits, &f, sizeof bits);
    return bits;
}

/* What method printf writes for a text. */
static void short_printf(char *buf, size_t room, float f) {
    for (int p = 1; p <= 9; p++) {
        snprintf(buf, room, "%.*g", p, (double)f);
        if ((float)strtod(buf, NULL) == f) break;
    }
}

static void fail(const char *form, float f, const char *got, const char *want) {
    if (__atomic_add_fetch(&failures, 1, __ATOMIC_RELAXED) <= 20) {
        fprintf(stderr, "%s of %.9g (bits %08x): \"%s\", printf \"%s\"\n", form, (double)f, bits_of(f), got, want);
    }
}

/* Must the digits cover it? (finite, and not below what vecfmt.h says) */
static bool in_range(float f) { return isfinite(f) && (f == 0 || fabsf(f) >= 1.1e-22f); }

static void check(uint32_t bits) {
    const float f = of_bits(bits);
    char got[VECFMT_MAX + 1], want[400]; /* (room for whatever the compiler thinks %g may write) */
    size_t n = vecfmt_nine_digits(got, f);
    got[n] = 0;
    if (n) {
        snprintf(want, sizeof want, "%.9g", (double)f);
        if (strcmp(got, want) != 0) fail("nine digits", f, got, want);
    } else if (in_range(f)) {
        fail("nine digits (not covered)", f, "", "");
    }
    n = vecfmt_short_digits(got, f);
    got[n] = 0;
    if (n) {
        short_printf(want, sizeof want, f);
        if (strcmp(got, want) != 0) fail("fewest digits", f, got, want);
        covered++;
    } else if (in_range(f)) {
        uncovered_short++; /* (a candidate at the edge of what reads back) */
    }
    /* the public calls give printf's bytes whatever the number */
    n = vecfmt_nine(got, f);
    snprintf(want, sizeof want, "%.9g", (double)f);
    if (n != strlen(want) || strcmp(got, want) != 0) fail("vecfmt_nine", f, got, want);
    n = vecfmt_short(got, f);
    short_printf(want, sizeof want, f);
    if (n != strlen(want) || strcmp(got, want) != 0) fail("vecfmt_short", f, got, want);
}

/* f and the floats around it. */
static void check_near(float f, int around) {
    const uint32_t bits = bits_of(f);
    for (int i = -around; i <= around; i++) {
        check(bits + (uint32_t)i);
        check((bits + (uint32_t)i) ^ 0x80000000u);
    }
}

static void check_buffers(void) {
    const float v[] = {0.1f, -0.25f, 1e-7f, 3, 123456.789f, 1e10f, -0.0f, 16777216, NAN, INFINITY, -INFINITY, 1e-30f, 0};
    StrBuf sb;
    sb_init(&sb);
    sb_puts(&sb, "x");
    vecfmt_row(&sb, v, sizeof v / sizeof *v);
    const char *row = "x0.100000001, -0.25, 1.00000001e-07, 3, 123456.789, 1e+10, -0, 16777216, null, null, null, 1e-30, 0";
    if (strcmp(sb.buf, row) != 0 || sb.len != strlen(row)) {
        fprintf(stderr, "vecfmt_row: \"%s\"\n", sb.buf);
        failures++;
    }
    sb_clear(&sb);
    vecfmt_text(&sb, v, 8);
    const char *text = "0.1,-0.25,1e-07,3,123456.79,1e+10,-0,16777216";
    if (strcmp(sb.buf, text) != 0 || sb.len != strlen(text)) {
        fprintf(stderr, "vecfmt_text: \"%s\"\n", sb.buf);
        failures++;
    }
    sb_clear(&sb);
    vecfmt_row(&sb, v, 0);
    vecfmt_text(&sb, v, 0);
    if (sb.len != 0 || sb.buf[0] != 0) {
        fprintf(stderr, "vecfmt of no numbers: \"%s\"\n", sb.buf);
        failures++;
    }
    sb_free(&sb);
}

static void quick(void) {
    check_buffers();
    for (uint32_t e = 0; e < 256; e++) check_near(of_bits(e << 23), 3); /* powers of two, the smallest, infinity */
    check_near(of_bits(0x7fc00000u), 1);                                /* not a number */
    for (int k = -45; k <= 38; k++) {                                   /* powers of ten, and 1 … 9 times them */
        for (int d = 1; d <= 9; d++) {
            char s[40];
            snprintf(s, sizeof s, "%de%d", d, k);
            check_near(strtof(s, NULL), 4);
        }
    }
    for (int i = 0; i <= 100000; i++) check(bits_of((float)i)); /* whole numbers */
    for (int i = 0; i < 2000; i++) check_near((float)i * 0.5f + 16777000.0f, 0);
    for (int i = 0; i < 20000; i++) { /* decimals of 1 … 9 digits at any size */
        const int digits = 1 + (int)(next() % 9), k = (int)(next() % 60) - 30;
        char s[64];
        snprintf(s, sizeof s, "%llue%d", (unsigned long long)(next() % 1000000000ull) % (unsigned long long)pow(10, digits), k);
        check_near(strtof(s, NULL), 1);
    }
    for (int i = 0; i < 150000; i++) check((uint32_t)next());                                              /* any bits */
    for (int i = 0; i < 100000; i++) check(bits_of(((float)(next() % 2000001) - 1000000.0f) * 2.5e-7f)); /* as in embeddings */
    for (int i = 0; i < 50000; i++) check(bits_of((float)(next() % 1000000) / (float)(1 + next() % 1000)));
    /* the digits must cover nearly all: the rest is at the edge of what reads back */
    if (uncovered_short > 100 + covered / 10000) {
        fprintf(stderr, "fewest digits: %lld of %lld not covered\n", uncovered_short, covered + uncovered_short);
        failures++;
    }
}

/* ---- all floats ---- */

/* The digits of a text's number that count (up to the exponent, from the
 * first that is not 0). */
static int digits_in(const char *s) {
    int n = 0;
    for (; *s && *s != 'e'; s++) {
        if (*s >= '1' && *s <= '9') n++;
        else if (*s == '0' && n) n++;
    }
    return n ? n : 1;
}

typedef struct Part {
    uint32_t lo, hi; /* high 16 bits of the floats, [lo, hi) */
    long long checked, no_nine, no_short;
} Part;

static void *all_run(void *arg) {
    Part *part = arg;
    char got[VECFMT_MAX + 1], want[400]; /* (room for whatever the compiler thinks %g may write) */
    for (uint64_t b = (uint64_t)part->lo << 16; b < (uint64_t)part->hi << 16; b++) {
        const uint32_t bits = (uint32_t)b;
        const float f = of_bits(bits);
        part->checked++;
        size_t n = vecfmt_nine_digits(got, f);
        got[n] = 0;
        if (n) {
            snprintf(want, sizeof want, "%.9g", (double)f);
            if (strcmp(got, want) != 0) fail("nine digits", f, got, want);
        } else {
            if (in_range(f)) fail("nine digits (not covered)", f, "", "");
            part->no_nine++;
        }
        n = vecfmt_short_digits(got, f);
        got[n] = 0;
        if (!n) {
            part->no_short++;
            continue;
        }
        const int p = digits_in(got);
        snprintf(want, sizeof want, "%.*g", p, (double)f);
        if (strcmp(got, want) != 0 || (float)strtod(got, NULL) != f) {
            fail("fewest digits", f, got, want);
            continue;
        }
        /* fewer digits must not read back: one fewer says it for all (the
         * nearer decimal of more digits is inside when the farther is),
         * unless the float is a power of two, whose lower side is narrower */
        for (int fewer = p - 1; fewer >= 1; fewer--) {
            snprintf(want, sizeof want, "%.*g", fewer, (double)f);
            if ((float)strtod(want, NULL) == f) fail("fewest digits (fewer read back)", f, got, want);
            if (bits & 0x7fffffu) break;
        }
    }
    return NULL;
}

static void all(int threads) {
    enum { MOST = 64 };
    pthread_t th[MOST];
    Part parts[MOST];
    if (threads < 1) threads = 1;
    if (threads > MOST) threads = MOST;
    for (int t = 0; t < threads; t++) {
        parts[t] = (Part){(uint32_t)(65536ll * t / threads), (uint32_t)(65536ll * (t + 1) / threads), 0, 0, 0};
        if (pthread_create(&th[t], NULL, all_run, &parts[t]) != 0) {
            fprintf(stderr, "no thread\n");
            exit(2);
        }
    }
    long long checked = 0, no_nine = 0, no_short = 0;
    for (int t = 0; t < threads; t++) {
        pthread_join(th[t], NULL);
        checked += parts[t].checked;
        no_nine += parts[t].no_nine;
        no_short += parts[t].no_short;
    }
    printf("%lld floats: %lld not covered by the nine digits, %lld by the fewest digits; %d differ from printf\n", checked,
           no_nine, no_short, failures);
}

int main(int argc, char **argv) {
    if (argc > 1 && strcmp(argv[1], "all") == 0) all(argc > 2 ? atoi(argv[2]) : 1);
    else quick();
    if (failures) {
        fprintf(stderr, "%d failures\n", failures);
        return 1;
    }
    return 0;
}
