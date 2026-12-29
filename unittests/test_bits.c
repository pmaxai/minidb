/* The short codes of ivf_bits.h: their estimates have no bias, the error
 * they state is about the one they make, and the kernels of this
 * processor give what the plain loops give. */
#include "../src/ivf_bits.h"
#include "../src/ivf_sure.h"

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

/* What the codes say for certain (ivf_sure.h): no row is nearer or farther,
 * and by both codes that is a narrow band. */
static void sure(Arena *a, uint32_t dims, uint32_t n, const float *x, const float *q, const float *rel, double qq, double qm, double d2, float mm,
                 const float *c, const uint8_t *codes, const uint8_t *codes2) {
    SureQuery s;
    sure_query(&s, rel, dims, a);
    CHECK(fabs(s.qq - qq) <= 1e-6 * qq);
    float *r = malloc(sizeof(float) * n), *est = malloc(sizeof(float) * n), *low = malloc(sizeof(float) * n), *high = malloc(sizeof(float) * n);
    for (uint32_t i = 0; i < n; i++) r[i] = (float)sqrt(2 * half_d2(x + (size_t)i * dims, c, dims));
    for (int both = 0; both < 2; both++) {
        sure_rows(&s, codes, both ? codes2 : NULL, r, n, qq / 2 - qm, d2, mm, est, low, high);
        uint32_t u[2][64];
        for (uint32_t kernel = 0; kernel < sure_kernels(); kernel++) {
            sure_sums(kernel, &s, codes, both ? codes2 : NULL, 64, u[kernel > 0]);
            CHECK(memcmp(u[0], u[kernel > 0], sizeof u[0]) == 0);
        }
        double wide = 0, can = 0;
        for (uint32_t i = 0; i < n; i++) {
            const double t = half_d2(x + (size_t)i * dims, q, dims);
            CHECK(low[i] <= t && t <= high[i] && low[i] <= est[i] && est[i] <= high[i]);
            wide += high[i] - low[i], can += 2 * r[i] * sqrt(d2);
        }
        if (!(wide < (both ? 0.3 : 0.75) * can)) printf("dims %u both %d: %g of %g\n", dims, both, wide, can), failed = 1;
        for (uint32_t i = 0; i < 9; i++) { /* (few rows: the same) */
            float e, l;
            const uint32_t at = i * 7;
            sure_rows(&s, codes + at * s.stride, both ? codes2 + at * s.stride2 : NULL, r + at, 1, qq / 2 - qm, d2, mm, &e, &l, NULL);
            CHECK(fabsf(e - est[at]) <= 1e-5f * (1 + fabsf(e)) && fabsf(l - low[at]) <= 1e-5f * (1 + fabsf(l)));
        }
    }
    free(r), free(est), free(low), free(high);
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
    sure(&a, dims, ROWS, x, q, rel, qq, qm, d2, mm, c, codes, codes2);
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

/* The scan by tables (bits_scan_cols): every row's estimate is the one its
 * signs and the query's tables give, with every kernel this processor has;
 * the rows kept are those within the limit, in order; and it is as near
 * the sum with the query itself as the tables allow (the planes' scan is
 * much farther). */
static void columns(uint32_t dims, uint32_t n) {
    Arena a;
    arena_init(&a, 1 << 16);
    const size_t stride = bits_stride(dims), stride2 = bits_stride2(dims), words = (dims + 63) / 64;
    float *c = malloc(sizeof(float) * dims), *x = malloc(sizeof(float) * dims), *q = malloc(sizeof(float) * dims);
    uint8_t *codes = calloc(n + 1, stride), *code2 = calloc(1, stride2);
    float mm = 0;
    for (uint32_t i = 0; i < dims; i++) c[i] = gauss() * 0.05f, mm += c[i] * c[i];
    for (uint32_t r = 0; r < n; r++) {
        for (uint32_t i = 0; i < dims; i++) x[i] = c[i] + gauss() * 0.02f;
        bits_code(x, c, c, mm, dims, codes + r * stride, code2);
    }
    for (uint32_t i = 0; i < dims; i++) q[i] = c[i] + gauss() * 0.02f;
    BitQuery b;
    bits_query(&b, q, dims, &a);
    bits_tables(&b, &a);
    CHECK(b.tab != NULL && ((uintptr_t)b.tab & 63) == 0 && b.tround >= 0);
    uint8_t *cols = aligned_alloc(64, bits_cols_room(dims, n) + 64);
    bits_cols_make(codes, n, dims, cols);
    uint32_t *out = malloc(sizeof(uint32_t) * (n + 64)), *kept = malloc(sizeof(uint32_t) * (n + 64));
    float *est = malloc(sizeof(float) * (n + 64)), *low = malloc(sizeof(float) * (n + 64)), *want = malloc(sizeof(float) * (n + 1));
    float *e2 = malloc(sizeof(float) * (n + 64)), *l2 = malloc(sizeof(float) * (n + 64));
    const float base = 0.37f, slack = 0.4f;
    double off = 0, exact2 = 0;
    for (uint32_t r = 0; r < n; r++) { /* what the tables say, and the sum with q itself */
        const uint8_t *code = codes + r * stride;
        BitNum num;
        memcpy(&num, code + 8 * words, sizeof num);
        uint32_t sum = 0;
        double sq = 0;
        for (size_t g = 0; g < words * 16; g++) sum += b.tab[16 * g + (code[g / 2] >> (4 * (g % 2)) & 15)];
        for (uint32_t i = 0; i < dims; i++) sq += (code[i / 8] >> (i % 8) & 1 ? 1.0 : -1.0) * q[i];
        want[r] = fmaf(-num.a, fmaf((float)sum, b.tstep, b.tzero), base + num.b);
        const double exact = base + num.b - num.a * sq;
        off += (want[r] - exact) * (want[r] - exact), exact2 += exact * exact;
    }
    CHECK(off < 1e-4 * exact2); /* (a hundredth of the estimates' size) */
    CHECK(bits_cols_have(dims) == (bits_cols_kernel() > 0 && dims <= 2048));
    for (int isa = 1; isa <= bits_cols_kernel() && bits_cols_have(dims); isa++) {
        CHECK(bits_scan_cols_isa(isa, &b, cols, n, base, slack, INFINITY, out, est, low) == n);
        for (uint32_t r = 0; r < n; r++) CHECK(out[r] == r && est[r] == want[r] && low[r] <= est[r]);
        float lim = low[n / 3]; /* some row's: it and all not above are kept */
        uint32_t m = 0;
        for (uint32_t r = 0; r < n; r++) {
            if (low[r] <= lim) kept[m++] = r;
        }
        const uint32_t got = bits_scan_cols_isa(isa, &b, cols, n, base, slack, lim, out, e2, l2);
        CHECK(got == m);
        for (uint32_t i = 0; i < got && i < m; i++) CHECK(out[i] == kept[i] && e2[i] == est[kept[i]] && l2[i] == low[kept[i]]);
    }
    free(c), free(x), free(q), free(codes), free(code2), free(cols), free(out), free(kept), free(est), free(low), free(want);
    free(e2), free(l2);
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
    columns(384, 1000);
    columns(384, 64);
    columns(64, 1);
    columns(100, 129);
    columns(1025, 70);
    columns(2048, 65);
    columns(4096, 10); /* (too many dimensions for the kernels: only the tables are checked) */
    return failed;
}
