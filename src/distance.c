/* Distance methods: see distance.h. */
#include "distance.h"
#include "neon.h"

#include <float.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#if defined(__x86_64__) || defined(__i386__)
#include <immintrin.h>
#define HAVE_X86 1
#endif

static double l2sq_scalar(const float *a, const float *b, uint32_t n) {
    double s = 0;
    for (uint32_t i = 0; i < n; i++) {
        double d = (double)a[i] - (double)b[i];
        s += d * d;
    }
    return s;
}

static void cos3_scalar(const float *a, const float *b, uint32_t n, double out[3]) {
    double dot = 0, na = 0, nb = 0;
    for (uint32_t i = 0; i < n; i++) {
        dot += (double)a[i] * (double)b[i];
        na += (double)a[i] * (double)a[i];
        nb += (double)b[i] * (double)b[i];
    }
    out[0] = dot;
    out[1] = na;
    out[2] = nb;
}

#ifdef HAVE_X86
#define AVX2 __attribute__((target("avx2,fma")))

AVX2 static inline double hsum256(__m256d v) {
    __m128d lo = _mm256_castpd256_pd128(v), hi = _mm256_extractf128_pd(v, 1);
    lo = _mm_add_pd(lo, hi);
    return _mm_cvtsd_f64(_mm_add_sd(lo, _mm_unpackhi_pd(lo, lo)));
}

/* 8 floats per step, widened to two registers of 4 doubles. */
AVX2 static double l2sq_avx2(const float *a, const float *b, uint32_t n) {
    __m256d s0 = _mm256_setzero_pd(), s1 = _mm256_setzero_pd();
    uint32_t i = 0;
    for (; i + 8 <= n; i += 8) {
        __m256 va = _mm256_loadu_ps(a + i), vb = _mm256_loadu_ps(b + i);
        __m256d d0 = _mm256_sub_pd(_mm256_cvtps_pd(_mm256_castps256_ps128(va)),
                                   _mm256_cvtps_pd(_mm256_castps256_ps128(vb)));
        __m256d d1 = _mm256_sub_pd(_mm256_cvtps_pd(_mm256_extractf128_ps(va, 1)),
                                   _mm256_cvtps_pd(_mm256_extractf128_ps(vb, 1)));
        s0 = _mm256_fmadd_pd(d0, d0, s0);
        s1 = _mm256_fmadd_pd(d1, d1, s1);
    }
    double s = hsum256(_mm256_add_pd(s0, s1));
    for (; i < n; i++) {
        double d = (double)a[i] - (double)b[i];
        s += d * d;
    }
    return s;
}

AVX2 static void cos3_avx2(const float *a, const float *b, uint32_t n, double out[3]) {
    __m256d d0 = _mm256_setzero_pd(), d1 = d0, a0 = d0, a1 = d0, b0 = d0, b1 = d0;
    uint32_t i = 0;
    for (; i + 8 <= n; i += 8) {
        __m256 va = _mm256_loadu_ps(a + i), vb = _mm256_loadu_ps(b + i);
        __m256d alo = _mm256_cvtps_pd(_mm256_castps256_ps128(va));
        __m256d ahi = _mm256_cvtps_pd(_mm256_extractf128_ps(va, 1));
        __m256d blo = _mm256_cvtps_pd(_mm256_castps256_ps128(vb));
        __m256d bhi = _mm256_cvtps_pd(_mm256_extractf128_ps(vb, 1));
        d0 = _mm256_fmadd_pd(alo, blo, d0);
        d1 = _mm256_fmadd_pd(ahi, bhi, d1);
        a0 = _mm256_fmadd_pd(alo, alo, a0);
        a1 = _mm256_fmadd_pd(ahi, ahi, a1);
        b0 = _mm256_fmadd_pd(blo, blo, b0);
        b1 = _mm256_fmadd_pd(bhi, bhi, b1);
    }
    double dot = hsum256(_mm256_add_pd(d0, d1));
    double na = hsum256(_mm256_add_pd(a0, a1));
    double nb = hsum256(_mm256_add_pd(b0, b1));
    for (; i < n; i++) {
        dot += (double)a[i] * (double)b[i];
        na += (double)a[i] * (double)a[i];
        nb += (double)b[i] * (double)b[i];
    }
    out[0] = dot;
    out[1] = na;
    out[2] = nb;
}

/* Products summed in 32-bit floats over blocks of 32 floats (4 FMA steps
 * per lane), each block's partial sums widened and added in doubles: half
 * the instructions of cos3_avx2, error ~1e-7 relative. */
AVX2 static inline void add_wide(__m256 v, __m256d *acc) {
    *acc = _mm256_add_pd(*acc, _mm256_cvtps_pd(_mm256_castps256_ps128(v)));
    *acc = _mm256_add_pd(*acc, _mm256_cvtps_pd(_mm256_extractf128_ps(v, 1)));
}

AVX2 static void cos3_avx2_f32b(const float *a, const float *b, uint32_t n, double out[3]) {
    __m256d dd = _mm256_setzero_pd(), da = dd, db = dd;
    uint32_t i = 0;
    for (; i + 32 <= n; i += 32) {
        __m256 d = _mm256_setzero_ps(), sa = d, sb = d;
        for (int k = 0; k < 32; k += 8) {
            __m256 va = _mm256_loadu_ps(a + i + k), vb = _mm256_loadu_ps(b + i + k);
            d = _mm256_fmadd_ps(va, vb, d);
            sa = _mm256_fmadd_ps(va, va, sa);
            sb = _mm256_fmadd_ps(vb, vb, sb);
        }
        add_wide(d, &dd);
        add_wide(sa, &da);
        add_wide(sb, &db);
    }
    double dot = hsum256(dd), na = hsum256(da), nb = hsum256(db);
    for (; i < n; i++) {
        dot += (double)a[i] * (double)b[i];
        na += (double)a[i] * (double)a[i];
        nb += (double)b[i] * (double)b[i];
    }
    out[0] = dot;
    out[1] = na;
    out[2] = nb;
}

/* Squared differences summed like cos3_avx2_f32b. */
AVX2 static double l2sq_avx2_f32b(const float *a, const float *b, uint32_t n) {
    __m256d acc = _mm256_setzero_pd();
    uint32_t i = 0;
    for (; i + 32 <= n; i += 32) {
        __m256 s = _mm256_setzero_ps();
        for (int k = 0; k < 32; k += 8) {
            __m256 d = _mm256_sub_ps(_mm256_loadu_ps(a + i + k), _mm256_loadu_ps(b + i + k));
            s = _mm256_fmadd_ps(d, d, s);
        }
        add_wide(s, &acc);
    }
    double r = hsum256(acc);
    for (; i < n; i++) {
        double d = (double)a[i] - (double)b[i];
        r += d * d;
    }
    return r;
}

/* avx2_f32b with 16 lanes: blocks of 64 floats (4 FMA steps per lane), the
 * rest by cos3_avx2_f32b. */
#define AVX512 __attribute__((target("avx512f,avx2,fma")))

AVX512 static inline void add_wide512(__m512 v, __m512d *acc) {
    __m256 lo = _mm512_castps512_ps256(v);
    __m256 hi = _mm256_castpd_ps(_mm512_extractf64x4_pd(_mm512_castps_pd(v), 1));
    *acc = _mm512_add_pd(*acc, _mm512_cvtps_pd(lo));
    *acc = _mm512_add_pd(*acc, _mm512_cvtps_pd(hi));
}

AVX512 static void cos3_avx512_f32b(const float *a, const float *b, uint32_t n, double out[3]) {
    __m512d dd = _mm512_setzero_pd(), da = dd, db = dd;
    uint32_t i = 0;
    for (; i + 64 <= n; i += 64) {
        __m512 d = _mm512_setzero_ps(), sa = d, sb = d;
        for (int k = 0; k < 64; k += 16) {
            __m512 va = _mm512_loadu_ps(a + i + k), vb = _mm512_loadu_ps(b + i + k);
            d = _mm512_fmadd_ps(va, vb, d);
            sa = _mm512_fmadd_ps(va, va, sa);
            sb = _mm512_fmadd_ps(vb, vb, sb);
        }
        add_wide512(d, &dd);
        add_wide512(sa, &da);
        add_wide512(sb, &db);
    }
    double tail[3] = {0, 0, 0};
    if (i < n) cos3_avx2_f32b(a + i, b + i, n - i, tail);
    out[0] = _mm512_reduce_add_pd(dd) + tail[0];
    out[1] = _mm512_reduce_add_pd(da) + tail[1];
    out[2] = _mm512_reduce_add_pd(db) + tail[2];
}
#endif

static const DistanceMethod methods[] = {
    {"scalar_f64", l2sq_scalar, cos3_scalar},
#ifdef HAVE_NEON
    {"neon_f32b", neon_l2sq, neon_cos3},
#endif
#ifdef HAVE_X86
    {"avx2_f64", l2sq_avx2, cos3_avx2},
    {"avx512_f32b", l2sq_avx2_f32b, cos3_avx512_f32b}, /* kept, no gain over avx2_f32b */
    {"avx2_f32b", l2sq_avx2_f32b, cos3_avx2_f32b},
#endif
};

static bool supported(const DistanceMethod *m) {
#ifdef HAVE_X86
    if (strncmp(m->name, "avx2_", 5) == 0) {
        return __builtin_cpu_supports("avx2") && __builtin_cpu_supports("fma");
    }
    if (strncmp(m->name, "avx512_", 7) == 0) {
        return __builtin_cpu_supports("avx512f") && __builtin_cpu_supports("avx2") && __builtin_cpu_supports("fma");
    }
#endif
    (void)m;
    return true;
}

bool distance_available(const char *name) {
    for (size_t i = 0; i < sizeof methods / sizeof *methods; i++) {
        if (strcmp(methods[i].name, name) == 0) return supported(&methods[i]);
    }
    return false;
}

const char *distance_default_name(void) {
    const char *best = methods[0].name;
    for (size_t i = 0; i < sizeof methods / sizeof *methods; i++) {
        if (supported(&methods[i])) best = methods[i].name; /* later = faster */
    }
    return best;
}

static const DistanceMethod *chosen;

const DistanceMethod *distance_method(void) {
    if (chosen) return chosen;
    const char *want = getenv("MINIDB_DISTANCE");
    const char *def = distance_default_name();
    const DistanceMethod *pick = NULL;
    for (size_t i = 0; i < sizeof methods / sizeof *methods; i++) {
        if (want && strcmp(methods[i].name, want) == 0 && supported(&methods[i])) pick = &methods[i];
    }
    for (size_t i = 0; !pick && i < sizeof methods / sizeof *methods; i++) {
        if (strcmp(methods[i].name, def) == 0) pick = &methods[i];
    }
    chosen = pick;
    return chosen;
}

/* 32-bit sums overflow for numbers beyond 1e18, and lose products below
 * 1e-38: sums that say so (or are of vectors as good as equal) are made
 * again in 64 bits. */
static bool in_range(double x) { return x > 1e-30 && x <= DBL_MAX; }

double distance_l2(const float *a, const float *b, uint32_t n) {
    const double r = distance_method()->l2sq(a, b, n);
    return sqrt(in_range(r) ? r : l2sq_scalar(a, b, n));
}

bool distance_cosine(const float *a, const float *b, uint32_t n, double *out) {
    double r[3];
    distance_method()->cos3(a, b, n, r);
    if (!in_range(r[1]) || !in_range(r[2])) cos3_scalar(a, b, n, r);
    if (r[1] == 0 || r[2] == 0) return false;
    double d = 1.0 - r[0] / (sqrt(r[1]) * sqrt(r[2]));
    *out = d < 0 ? 0 : d; /* rounding can give -2e-16 for equal vectors */
    return true;
}
