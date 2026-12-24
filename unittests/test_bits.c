/* The short codes of ivf_bits.h: their estimates have no bias, the error
 * they state is about the one they make, and the kernels of this
 * processor give what the plain loops give. */
#include "../src/ivf_bits.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failed;
#define CHECK(c) \
    do { \
        if (!(c)) printf("line %d: %s\n", __LINE__, #c), failed = 1; \
    } while (0)

static uint64_t state = 7;
static double unit(void) {
    state = state * 6364136223846793005ULL + 1442695040888963407ULL;
    return (double)(state >> 11) / 9007199254740992.0;
}
static float gauss(void) { return (float)(sqrt(-2 * log(unit() + 1e-300)) * cos(6.283185307179586 * unit())); }

static double half_d2(const float *x, const float *q, uint32_t n) {
    double s = 0;
    for (uint32_t i = 0; i < n; i++) s += ((double)x[i] - q[i]) * ((double)x[i] - q[i]);
    return s / 2;
}

/* A query's planes made 4 dimensions at a time (bits_planes way 1) are
 * the planes made one by one: the same bits; the step and the two sums
 * over the dimensions as near as their order of adding allows. (Random numbers
 * of its own: the tests below keep theirs.) */
static void query_planes(uint32_t dims, int kind) {
    static uint64_t own = 99;
    float *q = malloc(sizeof(float) * dims);
    for (uint32_t i = 0; i < dims; i++) {
        own = own * 6364136223846793005ULL + 1442695040888963407ULL;
        const double u = (double)(own >> 11) / 9007199254740992.0 - 0.5;
        /* 0: all alike; 1: a few far beyond the cut-off; 2: zeros; 3: one number only */
        q[i] = kind == 0 ? (float)(u * 0.2) : kind == 1 ? (float)(i % 37 == 5 ? u * 40 : u * 0.1) : kind == 2 ? 0 : i == dims / 2 ? 3.5f : 0;
    }
    const size_t pad = ((size_t)(dims + 63) / 64 + 7) / 8 * 8;
    for (int set = 0; set < 2; set++) {
        const int nb = set ? 6 : 4;
        const double cut = set ? 5 : 4;
        uint64_t *one = calloc(pad * 6, 8), *two = calloc(pad * 6, 8);
        double step1, step2, sum1, sum2;
        const double lost1 = bits_planes(0, q, dims, nb, cut, pad, one, &step1, &sum1);
        const double lost2 = bits_planes(1, q, dims, nb, cut, pad, two, &step2, &sum2);
        CHECK(memcmp(one, two, pad * 6 * 8) == 0);
        CHECK(fabs(step1 - step2) <= 1e-12 * step1); /* (from Σ q², added up in another order) */
        CHECK(fabs(sum1 - sum2) <= 1e-9 * step1 * dims * 64 && fabs(lost1 - lost2) <= 1e-9 * (lost1 + 1e-30));
        free(one), free(two);
    }
    free(q);
}

/* Rows around a centroid c, a query near it (near) or anywhere. */
static void try(uint32_t dims, float spread, bool near) {
    enum { ROWS = 4000 };
    float mm = 0;
    float *c = malloc(sizeof(float) * dims), *from = malloc(sizeof(float) * dims), *m = malloc(sizeof(float) * dims),
          *rel = malloc(sizeof(float) * dims), *x = malloc(sizeof(float) * dims * ROWS), *q = malloc(sizeof(float) * dims);
    size_t w = bits_stride(dims), w2 = bits_stride2(dims);
    uint8_t *codes = calloc(ROWS, w), *codes2 = calloc(ROWS, w2);
    double qm = 0, qq = 0, d2 = 0;
    for (uint32_t i = 0; i < dims; i++) c[i] = i % 40 == 5 ? 0 : gauss(); /* (some models have dimensions always about 0) */
    for (uint32_t i = 0; i < dims; i++) { /* the point both are measured from: all are far from 0 */
        from[i] = i % 40 == 5 ? 0 : 3 * gauss();
        c[i] += from[i];
        m[i] = c[i] - from[i];
        mm += m[i] * m[i];
    }
    for (uint32_t i = 0; i < dims; i++) {
        q[i] = near ? c[i] + spread * gauss() : from[i] + gauss();
        rel[i] = q[i] - from[i];
        qm += (double)rel[i] * m[i], qq += (double)rel[i] * rel[i], d2 += ((double)q[i] - c[i]) * ((double)q[i] - c[i]);
    }
    for (int r = 0; r < ROWS; r++) {
        for (uint32_t i = 0; i < dims; i++) x[(size_t)r * dims + i] = r ? c[i] + spread * gauss() : c[i];
        for (uint32_t i = 5; r && i < dims; i += 40) x[(size_t)r * dims + i] = c[i] == 0 ? -1e-20f : c[i];
        bits_code(x + (size_t)r * dims, c, m, mm, dims, codes + (size_t)r * w, codes2 + (size_t)r * w2);
    }
    Arena a;
    arena_init(&a, 4096);
    BitQuery b;
    bits_query(&b, rel, dims, &a);
    uint32_t out[ROWS];
    float est[ROWS], low[ROWS], base = (float)(qq / 2 - qm);
    CHECK(bits_scan(&b, codes, ROWS, base, 0, INFINITY, out, est, low) == ROWS);
    double m1 = 0, s1 = 0, m2 = 0, s2 = 0, w1 = sqrt(d2 + b.round), w22 = sqrt(d2 + b.round2);
    float slack = (float)w1;
    for (int r = 1; r < ROWS; r++) {
        double t = half_d2(x + (size_t)r * dims, q, dims);
        BitNum n;
        memcpy(&n, codes + (size_t)r * w + (w - sizeof n), sizeof n);
        double z = (est[r] - t) / (n.err * w1);
        float err, e2 = bits_refine(&b, codes + (size_t)r * w, codes2 + (size_t)r * w2, base, &err);
        double z2 = (e2 - t) / (err * w22);
        m1 += z, s1 += z * z, m2 += z2, s2 += z2 * z2;
        CHECK(out[r] == (uint32_t)r && low[r] == est[r]);
    }
    m1 /= ROWS, m2 /= ROWS, s1 = sqrt(s1 / ROWS), s2 = sqrt(s2 / ROWS);
    /* (one query and centroid: the dimensions that are always 0 shift all
     * rows a little the same way) */
    if (!(fabs(m1) < 0.9 && fabs(m2) < 0.9 && s1 > 0.6 && s1 < 1.15 && s2 > 0.5 && s2 < 1.15)) {
        printf("dims %u spread %g near %d: errors mean %.3f %.3f sd %.3f %.3f\n", dims, spread, near, m1, m2, s1, s2);
        failed = 1;
    }
    CHECK(fabs(est[0] - d2 / 2) < 1e-4 * (1 + d2)); /* x = c: exact */
    /* the rows within a limit, and only they */
    float lim = est[ROWS / 2];
    uint32_t n = bits_scan(&b, codes, ROWS, base, slack, lim, out, est + 0, low), at = 0;
    uint32_t *all = malloc(sizeof(uint32_t) * ROWS);
    float *e2 = malloc(sizeof(float) * ROWS), *l2 = malloc(sizeof(float) * ROWS);
    bits_scan(&b, codes, ROWS, base, slack, INFINITY, all, e2, l2);
    for (uint32_t r = 0; r < ROWS; r++) {
        if (l2[r] > lim) continue;
        CHECK(at < n && out[at] == r && est[at] == e2[r] && low[at] == l2[r]);
        at++;
    }
    CHECK(at == n);
    free(all), free(e2), free(l2);
    free(c), free(from), free(m), free(rel), free(x), free(q), free(codes), free(codes2);
    arena_free(&a);
}

int main(void) {
    CHECK(bits_stride(63) == 0 && bits_stride(384) == 64 && bits_stride2(384) == 128);
    for (int kind = 0; kind < 4; kind++) {
        const uint32_t sizes[] = {64, 100, 384, 385, 1025, 2048, 4095};
        for (size_t i = 0; i < sizeof sizes / sizeof *sizes; i++) query_planes(sizes[i], kind);
    }
    const uint32_t dims[] = {64, 100, 384, 385, 512, 768, 1025};
    for (size_t i = 0; i < sizeof dims / sizeof *dims; i++) {
        try(dims[i], 0.45f, true);
        try(dims[i], 0.45f, false);
        try(dims[i], 1.5f, false);
    }
    return failed;
}
