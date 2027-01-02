/* The vector index's NEON kernels (ivf_neon.h) against plain loops: on
 * ARM64 the real ones, elsewhere on the C model of the intrinsics. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if !defined(__aarch64__) || defined(NEON_MODEL)
#undef NEON_MODEL
#define NEON_MODEL 1
#include "../src/ivf_neon.c"
#else
#include "ivf_neon.h"
#endif

static int bad;
#define CHECK(c, ...) \
    do { \
        if (!(c)) { \
            bad++; \
            printf("%s:%d: %s: ", __FILE__, __LINE__, #c); \
            printf(__VA_ARGS__); \
            printf("\n"); \
        } \
    } while (0)

static float rnd(void) { return (float)rand() / (float)RAND_MAX * 2 - 1; }
static bool near(double a, double b, double rel) { return fabs(a - b) <= rel * (1 + fabs(b)); }

static void bytes(void) {
    enum { N = 23, PAD = 448 };
    static uint8_t q[PAD];
    static int8_t c[N * PAD];
    int32_t sum[N], out[N], at[N];
    uint32_t rows[N];
    for (uint32_t pad = 64; pad <= PAD; pad += 64) {
        for (uint32_t i = 0; i < pad; i++) q[i] = (uint8_t)rand();
        for (size_t i = 0; i < N * (size_t)pad; i++) c[i] = (int8_t)(rand() % 20 == 0 ? -128 : rand());
        for (int r = 0; r < N; r++) {
            sum[r] = 0;
            for (uint32_t i = 0; i < pad; i++) sum[r] += c[(size_t)r * pad + i];
            rows[r] = (uint32_t)(rand() % N);
        }
#ifndef NEON_MODEL
        if (!neon_has_sdot()) return;
#endif
        for (int n = 0; n <= N; n++) {
            neon_bytes_dots(q, c, pad, sum, n, out);
            neon_bytes_dots_at(q, c, pad, sum, rows, n, at);
            for (int r = 0; r < n; r++) {
                int32_t s = 0, t = 0;
                for (uint32_t i = 0; i < pad; i++) s += q[i] * c[(size_t)r * pad + i], t += q[i] * c[(size_t)rows[r] * pad + i];
                CHECK(out[r] == s && at[r] == t, "%u, row %d of %d", pad, r, n);
            }
        }
    }
}

static uint32_t weighted(const uint8_t *code, const uint64_t *plane, size_t pad, uint32_t words, int nb) {
    uint32_t u = 0;
    for (uint32_t w = 0; w < words; w++) {
        uint64_t x;
        memcpy(&x, code + 8 * (size_t)w, 8);
        for (int p = 0; p < nb; p++) u += (uint32_t)__builtin_popcountll(x & plane[(size_t)p * pad + w]) << p;
    }
    return u;
}

static void scans(uint32_t dims) {
    enum { N = 150 };
    Arena a;
    arena_init(&a, 1 << 16);
    float *q = arena_alloc(&a, sizeof(float) * (dims + 64));
    for (uint32_t i = 0; i < dims; i++) q[i] = rnd() * rnd();
    BitQuery b;
    bits_query(&b, q, dims, &a);
    bits_tables(&b, &a);
    /* the tables against sums one by one */
    const uint32_t groups = (dims + 63) / 64 * 16;
    uint8_t *tab = arena_alloc(&a, 16 * (size_t)groups);
    float range, lost;
    double least, all, neg = 0, sum = 0, off = 0;
    neon_bit_tables(q, groups, tab, &range, &least, &all, &lost);
    for (uint32_t i = 0; i < dims; i++) neg += q[i] < 0 ? q[i] : 0, sum += q[i];
    CHECK(near(least, neg, 1e-6) && near(all, sum, 1e-6), "%u: %g %g, %g %g", dims, least, neg, all, sum);
    for (uint32_t g = 0; g < groups; g++) {
        for (int m = 0; m < 16; m++) {
            double e = 0;
            for (int k = 0; k < 4; k++) e += (m >> k & 1 ? (double)q[4 * g + (uint32_t)k] : 0) - (q[4 * g + (uint32_t)k] < 0 ? (double)q[4 * g + (uint32_t)k] : 0);
            const double d = tab[16 * g + (uint32_t)m] - e * 127 / range;
            CHECK(fabs(d) < 0.5001 && tab[16 * g + (uint32_t)m] <= 127, "%u, group %u, entry %d: %g", dims, g, m, d);
            off += d * d;
        }
    }
    CHECK(near(lost, off, 1e-3), "%u: %g, not %g", dims, lost, off);
    /* codes at random: the scans do not ask whether they are of a vector */
    const size_t w = bits_stride(dims), w2 = bits_stride2(dims);
    uint8_t *codes = arena_alloc(&a, N * w), *codes2 = arena_alloc(&a, N * w2);
    for (size_t i = 0; i < N * w; i++) codes[i] = (uint8_t)rand();
    for (size_t i = 0; i < N * w2; i++) codes2[i] = (uint8_t)rand();
    for (int r = 0; r < N; r++) {
        const BitNum n = {fabsf(rnd()), rnd(), fabsf(rnd()), (float)(rand() % (int)dims)};
        memcpy(codes + (size_t)r * w + 8 * (size_t)b.words, &n, sizeof n);
    }
    char *mem = arena_alloc(&a, bits_cols_room(dims, N) + 64);
    uint8_t *cols = (uint8_t *)(mem + (64 - (uintptr_t)mem % 64) % 64);
    bits_cols_make(codes, N, dims, cols);
    uint32_t out[N];
    float est[N], low[N];
    for (int round = 0; round < 6; round++) {
        const uint32_t n = (uint32_t)(rand() % (N + 1));
        const float base = rnd(), slack = fabsf(rnd()), lim = round % 3 == 0 ? INFINITY : rnd() * 3;
        for (int by = 0; by < 2; by++) { /* row by row, and by columns */
            const uint32_t got = by ? neon_scan_cols(&b, cols, n, base, slack, lim, out, est, low)
                                    : neon_scan_rows(&b, codes, n, base, slack, lim, out, est, low);
            uint32_t k = 0;
            for (uint32_t r = 0; r < n; r++) {
                BitNum m;
                memcpy(&m, codes + r * w + 8 * (size_t)b.words, sizeof m);
                double sq;
                if (by) {
                    uint32_t u = 0;
                    for (uint32_t g = 0; g < groups; g++) u += b.tab[16 * (size_t)g + (codes[r * w + g / 2] >> (g % 2 * 4) & 15)];
                    sq = (double)b.tstep * u + b.tzero;
                } else {
                    sq = (double)b.step * (2.0 * weighted(codes + r * w, b.plane, b.pad, b.words, 4) - 15.0 * m.ones) + b.zero;
                }
                const double d = (double)base + m.b - m.a * sq, l = d - (double)slack * m.err;
                if (fabs(l - lim) < 1e-5 * (1 + fabs(l))) { /* (either way) */
                    k += k < got && out[k] == r;
                    continue;
                }
                if (l > lim) continue;
                CHECK(k < got && out[k] == r && near(est[k], d, 1e-5 * (1 + fabs(sq))) && near(low[k], l, 1e-5 * (1 + fabs(sq))), "%u, by %d, row %u of %u: %g", dims, by, r, n, d);
                k++;
            }
            CHECK(k == got, "%u, by %d: %u, not %u", dims, by, got, k);
        }
    }
    for (int r = 0; r < N; r++) {
        const uint8_t *c = codes + (size_t)r * w, *c2 = codes2 + (size_t)r * w2;
        const uint32_t u = 4 * weighted(c, b.plane2, b.pad, b.words, 6) + 2 * weighted(c2, b.plane2, b.pad, b.words, 6) +
                           weighted(c2 + 8 * (size_t)b.words, b.plane2, b.pad, b.words, 6), v = neon_refine(&b, c, c2);
        CHECK(u == v, "%u, row %d: %u, not %u", dims, r, v, u);
    }
    /* a query's levels */
    for (int nb = 4; nb <= 8; nb++) {
        const double half = ((1 << nb) - 1) / 2.0, step = 1.7 / half;
        const size_t pad = (dims + 63) / 64;
        uint64_t *plane = arena_alloc(&a, sizeof(uint64_t) * pad * 8);
        double total, gone = neon_planes(q, dims, nb, half, step, pad, plane, &total), lost2 = 0, total2 = 0;
        for (uint32_t i = 0; i < dims; i++) {
            double x = floor(q[i] / step + half + 0.5);
            x = x < 0 ? 0 : x > 2 * half ? 2 * half : x;
            int u = 0;
            for (int p = 0; p < nb; p++) u |= (int)(plane[(size_t)p * pad + i / 64] >> (i % 64) & 1) << p;
            CHECK(u == (int)x, "%u in %d bits, %u: %d, not %g", dims, nb, i, u, x);
            total2 += (x - half) * step;
            lost2 += pow((x - half) * step - q[i], 2);
        }
        CHECK(near(total, total2, 1e-9) && near(gone, lost2, 1e-9), "%u in %d bits: %g %g, %g %g", dims, nb, total, total2, gone, lost2);
    }
    arena_free(&a);
}

int main(void) {
    srand(5);
    bytes();
    static const uint32_t dims[] = {64, 65, 100, 128, 200, 256, 300, 384, 500, 768, 1024, 1536, 2048};
    for (size_t i = 0; i < sizeof dims / sizeof *dims; i++) scans(dims[i]);
    if (bad) printf("%d checks failed\n", bad);
    return bad != 0;
}
