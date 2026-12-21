/* f32 kernels of the BERT forward pass (bert.c): dot products, the
 * blocked matrix product, axpy, GELU and layernorm, in AVX2+FMA when the
 * processor has it (chosen once by bert_ops_init), else plain loops. */
#include "bert_ops.h"
#include "neon.h"

#include <math.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#if defined(__x86_64__) || defined(__i386__)
#include <immintrin.h>
#define HAVE_X86 1
#endif

static float dot_scalar(const float *a, const float *b, int n) {
    float s = 0;
    for (int i = 0; i < n; i++) s += a[i] * b[i];
    return s;
}

#ifdef HAVE_X86
__attribute__((target("avx2,fma"))) static float dot_avx2(const float *a, const float *b, int n) {
    __m256 s0 = _mm256_setzero_ps(), s1 = s0, s2 = s0, s3 = s0;
    int i = 0;
    for (; i + 32 <= n; i += 32) {
        s0 = _mm256_fmadd_ps(_mm256_loadu_ps(a + i), _mm256_loadu_ps(b + i), s0);
        s1 = _mm256_fmadd_ps(_mm256_loadu_ps(a + i + 8), _mm256_loadu_ps(b + i + 8), s1);
        s2 = _mm256_fmadd_ps(_mm256_loadu_ps(a + i + 16), _mm256_loadu_ps(b + i + 16), s2);
        s3 = _mm256_fmadd_ps(_mm256_loadu_ps(a + i + 24), _mm256_loadu_ps(b + i + 24), s3);
    }
    for (; i + 8 <= n; i += 8) s0 = _mm256_fmadd_ps(_mm256_loadu_ps(a + i), _mm256_loadu_ps(b + i), s0);
    __m256 s = _mm256_add_ps(_mm256_add_ps(s0, s1), _mm256_add_ps(s2, s3));
    __m128 h = _mm_add_ps(_mm256_castps256_ps128(s), _mm256_extractf128_ps(s, 1));
    h = _mm_add_ps(h, _mm_movehl_ps(h, h));
    h = _mm_add_ss(h, _mm_shuffle_ps(h, h, 1));
    float r = _mm_cvtss_f32(h);
    for (; i < n; i++) r += a[i] * b[i];
    return r;
}
#endif

#ifdef HAVE_NEON
static float dot_neon(const float *a, const float *b, int n) { return neon_dot(a, b, (uint32_t)n); }
#endif

static float (*dot)(const float *, const float *, int);

float bert_dot(const float *a, const float *b, int n) { return dot(a, b, n); }

#ifdef HAVE_X86
__attribute__((target("avx2,fma"))) static inline float hsum8(__m256 s) {
    __m128 h = _mm_add_ps(_mm256_castps256_ps128(s), _mm256_extractf128_ps(s, 1));
    h = _mm_add_ps(h, _mm_movehl_ps(h, h));
    h = _mm_add_ss(h, _mm_shuffle_ps(h, h, 1));
    return _mm_cvtss_f32(h);
}

/* 4 tokens × 2 outputs per block: each loaded chunk of X feeds two FMAs
 * and each chunk of W four, instead of one FMA per two loads. in must be
 * a multiple of 8 (checked by the caller). */
__attribute__((target("avx2,fma"))) static void linear_avx2(const float *X, int T, int in, const float *W,
                                                           const float *b, int out, int o0, int o1, float *Y) {
    int t = 0;
    for (; t + 4 <= T; t += 4) {
        const float *x0 = X + (size_t)t * (size_t)in, *x1 = x0 + in, *x2 = x1 + in, *x3 = x2 + in;
        int o = o0;
        for (; o + 2 <= o1; o += 2) {
            const float *w0 = W + (size_t)o * (size_t)in, *w1 = w0 + in;
            __m256 a00 = _mm256_setzero_ps(), a01 = a00, a10 = a00, a11 = a00, a20 = a00, a21 = a00, a30 = a00,
                   a31 = a00;
            for (int k = 0; k < in; k += 8) {
                __m256 v0 = _mm256_loadu_ps(w0 + k), v1 = _mm256_loadu_ps(w1 + k);
                __m256 x = _mm256_loadu_ps(x0 + k);
                a00 = _mm256_fmadd_ps(x, v0, a00);
                a01 = _mm256_fmadd_ps(x, v1, a01);
                x = _mm256_loadu_ps(x1 + k);
                a10 = _mm256_fmadd_ps(x, v0, a10);
                a11 = _mm256_fmadd_ps(x, v1, a11);
                x = _mm256_loadu_ps(x2 + k);
                a20 = _mm256_fmadd_ps(x, v0, a20);
                a21 = _mm256_fmadd_ps(x, v1, a21);
                x = _mm256_loadu_ps(x3 + k);
                a30 = _mm256_fmadd_ps(x, v0, a30);
                a31 = _mm256_fmadd_ps(x, v1, a31);
            }
            float *y = Y + (size_t)t * (size_t)out + (size_t)o;
            y[0] = b[o] + hsum8(a00);
            y[1] = b[o + 1] + hsum8(a01);
            y[out] = b[o] + hsum8(a10);
            y[out + 1] = b[o + 1] + hsum8(a11);
            y[2 * out] = b[o] + hsum8(a20);
            y[2 * out + 1] = b[o + 1] + hsum8(a21);
            y[3 * out] = b[o] + hsum8(a30);
            y[3 * out + 1] = b[o + 1] + hsum8(a31);
        }
        for (; o < o1; o++) {
            for (int r = 0; r < 4; r++) {
                Y[(size_t)(t + r) * (size_t)out + (size_t)o] = b[o] + dot(X + (size_t)(t + r) * (size_t)in, W + (size_t)o * (size_t)in, in);
            }
        }
    }
    for (; t < T; t++) {
        for (int o = o0; o < o1; o++) {
            Y[(size_t)t * (size_t)out + (size_t)o] = b[o] + dot(X + (size_t)t * (size_t)in, W + (size_t)o * (size_t)in, in);
        }
    }
}
#endif

#ifdef HAVE_X86
static bool use_avx2;
/* Processors with AVX512-BF16 (2020 and later) only: older ones clock
 * down for 512-bit products. */
static bool use_avx512;
#endif
static bool libm_gelu; /* MINIDB_EMBED=bert_f32_erff */

bool bert_ops_libm_gelu(void) { return libm_gelu; }

/* c += p * v over n floats (attention: context += weight × value). */
#ifndef HAVE_NEON
static void axpy_scalar(float *restrict c, const float *restrict v, float p, int n) {
    for (int d = 0; d < n; d++) c[d] += p * v[d];
}
#endif

#ifdef HAVE_X86
__attribute__((target("avx2,fma"))) static void axpy_avx2(float *restrict c, const float *restrict v, float p, int n) {
    __m256 pp = _mm256_set1_ps(p);
    int d = 0;
    for (; d + 8 <= n; d += 8) _mm256_storeu_ps(c + d, _mm256_fmadd_ps(pp, _mm256_loadu_ps(v + d), _mm256_loadu_ps(c + d)));
    for (; d < n; d++) c[d] += p * v[d];
}
#endif

void bert_axpy(float *restrict c, const float *restrict v, float p, int n) {
#ifdef HAVE_X86
    if (use_avx2) {
        axpy_avx2(c, v, p, n);
        return;
    }
#endif
#ifdef HAVE_NEON
    neon_axpy(c, v, p, n);
#else
    axpy_scalar(c, v, p, n);
#endif
}

void bert_ops_init(void) {
    if (dot) return;
    const char *env = getenv("MINIDB_EMBED");
    libm_gelu = env && strcmp(env, "bert_f32_erff") == 0;
    dot = dot_scalar;
#ifdef HAVE_X86
    if (__builtin_cpu_supports("avx2") && __builtin_cpu_supports("fma")) {
        dot = dot_avx2;
        use_avx2 = true;
#ifdef __x86_64__
        use_avx512 = __builtin_cpu_supports("avx512f") && __builtin_cpu_supports("avx512bf16");
#endif
    }
#endif
#ifdef HAVE_NEON
    dot = dot_neon;
#endif
}

/* Y[t][o] = b[o] + X[t]·W[o] for outputs o0 ≤ o < o1 (W is out × in, as
 * in a PyTorch Linear). */
void bert_linear_range(const float *X, int T, int in, const float *W, const float *b, int out, int o0, int o1,
                       float *Y) {
#ifdef HAVE_X86
    if (use_avx2 && in % 8 == 0) {
        linear_avx2(X, T, in, W, b, out, o0, o1, Y);
        return;
    }
#endif
#ifdef HAVE_NEON
    if (in % 4 == 0) {
        neon_linear(X, T, in, W, b, out, o0, o1, Y);
        return;
    }
#endif
    for (int o = o0; o < o1; o++) {
        const float *w = W + (size_t)o * (size_t)in;
        for (int t = 0; t < T; t++) Y[(size_t)t * (size_t)out + (size_t)o] = b[o] + dot(X + (size_t)t * (size_t)in, w, in);
    }
}

/* GELU (erf form): x/2 · (1 + erf(x/√2)). The AVX2 version uses erf ≈
 * 1 − (a1·t + … + a5·t⁵)·e^(−z²), t = 1/(1 + p·z) (Abramowitz–Stegun
 * 7.1.26, |error| ≤ 1.5e-7) with a Cephes-style polynomial e^x; erff
 * itself was about a sixth of all instructions of a forward pass. */
static void gelu_scalar(float *v, size_t n) {
    for (size_t k = 0; k < n; k++) v[k] = 0.5f * v[k] * (1.0f + erff(v[k] * 0.70710678118654752f));
}

#ifdef HAVE_X86
/* e^x for x ≤ 0 (clamped at −87). */
__attribute__((target("avx2,fma"))) static inline __m256 exp_neg_avx2(__m256 x) {
    x = _mm256_max_ps(x, _mm256_set1_ps(-87.0f));
    __m256 fx = _mm256_floor_ps(_mm256_fmadd_ps(x, _mm256_set1_ps(1.44269504088896341f), _mm256_set1_ps(0.5f)));
    x = _mm256_fnmadd_ps(fx, _mm256_set1_ps(0.693359375f), x);
    x = _mm256_fnmadd_ps(fx, _mm256_set1_ps(-2.12194440e-4f), x);
    __m256 y = _mm256_set1_ps(1.9875691500e-4f);
    y = _mm256_fmadd_ps(y, x, _mm256_set1_ps(1.3981999507e-3f));
    y = _mm256_fmadd_ps(y, x, _mm256_set1_ps(8.3334519073e-3f));
    y = _mm256_fmadd_ps(y, x, _mm256_set1_ps(4.1665795894e-2f));
    y = _mm256_fmadd_ps(y, x, _mm256_set1_ps(1.6666665459e-1f));
    y = _mm256_fmadd_ps(y, x, _mm256_set1_ps(5.0000001201e-1f));
    y = _mm256_fmadd_ps(y, _mm256_mul_ps(x, x), _mm256_add_ps(x, _mm256_set1_ps(1.0f)));
    __m256i e = _mm256_slli_epi32(_mm256_add_epi32(_mm256_cvtps_epi32(fx), _mm256_set1_epi32(127)), 23);
    return _mm256_mul_ps(y, _mm256_castsi256_ps(e));
}

__attribute__((target("avx2,fma"))) static void gelu_avx2(float *v, size_t n) {
    const __m256 sign = _mm256_set1_ps(-0.0f), one = _mm256_set1_ps(1.0f), half = _mm256_set1_ps(0.5f);
    size_t k = 0;
    for (; k + 8 <= n; k += 8) {
        __m256 x = _mm256_loadu_ps(v + k);
        __m256 z = _mm256_mul_ps(x, _mm256_set1_ps(0.70710678118654752f));
        __m256 az = _mm256_andnot_ps(sign, z);
        __m256 t = _mm256_div_ps(one, _mm256_fmadd_ps(az, _mm256_set1_ps(0.3275911f), one));
        __m256 p = _mm256_set1_ps(1.061405429f);
        p = _mm256_fmadd_ps(p, t, _mm256_set1_ps(-1.453152027f));
        p = _mm256_fmadd_ps(p, t, _mm256_set1_ps(1.421413741f));
        p = _mm256_fmadd_ps(p, t, _mm256_set1_ps(-0.284496736f));
        p = _mm256_fmadd_ps(p, t, _mm256_set1_ps(0.254829592f));
        p = _mm256_mul_ps(p, t);
        __m256 e = exp_neg_avx2(_mm256_xor_ps(_mm256_mul_ps(az, az), sign));
        __m256 erf_abs = _mm256_fnmadd_ps(p, e, one);
        __m256 erf = _mm256_or_ps(erf_abs, _mm256_and_ps(z, sign));
        _mm256_storeu_ps(v + k, _mm256_mul_ps(_mm256_mul_ps(half, x), _mm256_add_ps(one, erf)));
    }
    gelu_scalar(v + k, n - k);
}
#endif

void bert_gelu(float *v, size_t n) {
#ifdef HAVE_X86
    if (use_avx2 && !libm_gelu) {
        gelu_avx2(v, n);
        return;
    }
#endif
#ifdef HAVE_NEON
    if (!libm_gelu) {
        neon_gelu(v, n);
        return;
    }
#endif
    gelu_scalar(v, n);
}

#ifdef HAVE_X86
/* The same sums in 8 double lanes (the scalar loop waits on each add). */
__attribute__((target("avx2,fma"))) static void layernorm_avx2(float *x, int n, const float *w, const float *b,
                                                              float eps) {
    __m256d s0 = _mm256_setzero_pd(), s1 = s0;
    int i = 0;
    for (; i + 8 <= n; i += 8) {
        __m256 v = _mm256_loadu_ps(x + i);
        s0 = _mm256_add_pd(s0, _mm256_cvtps_pd(_mm256_castps256_ps128(v)));
        s1 = _mm256_add_pd(s1, _mm256_cvtps_pd(_mm256_extractf128_ps(v, 1)));
    }
    double t[4];
    _mm256_storeu_pd(t, _mm256_add_pd(s0, s1));
    double mean = t[0] + t[1] + t[2] + t[3];
    for (int j = i; j < n; j++) mean += x[j];
    mean /= n;
    __m256d m = _mm256_set1_pd(mean);
    s0 = _mm256_setzero_pd();
    s1 = s0;
    for (i = 0; i + 8 <= n; i += 8) {
        __m256 v = _mm256_loadu_ps(x + i);
        __m256d d0 = _mm256_sub_pd(_mm256_cvtps_pd(_mm256_castps256_ps128(v)), m);
        __m256d d1 = _mm256_sub_pd(_mm256_cvtps_pd(_mm256_extractf128_ps(v, 1)), m);
        s0 = _mm256_fmadd_pd(d0, d0, s0);
        s1 = _mm256_fmadd_pd(d1, d1, s1);
    }
    _mm256_storeu_pd(t, _mm256_add_pd(s0, s1));
    double var = t[0] + t[1] + t[2] + t[3];
    for (int j = i; j < n; j++) var += (x[j] - mean) * (x[j] - mean);
    var /= n;
    float inv = (float)(1.0 / sqrt(var + eps)), fm = (float)mean;
    __m256 vi = _mm256_set1_ps(inv), vm = _mm256_set1_ps(fm);
    for (i = 0; i + 8 <= n; i += 8) {
        __m256 y = _mm256_mul_ps(_mm256_sub_ps(_mm256_loadu_ps(x + i), vm), vi);
        _mm256_storeu_ps(x + i, _mm256_fmadd_ps(y, _mm256_loadu_ps(w + i), _mm256_loadu_ps(b + i)));
    }
    for (; i < n; i++) x[i] = (float)((x[i] - mean) * inv) * w[i] + b[i];
}
#endif

#ifdef __x86_64__
/* x += a, then the layernorm, in floats: two passes for mean and
 * variance, so nothing cancels, each 64 numbers at a time (one sum would
 * wait for its last addition: 2.3 times as long). */
__attribute__((target("avx512f"))) static void layernorm_avx512(float *x, const float *a, int n, const float *w,
                                                                const float *b, float eps) {
    const int whole = n / 64 * 64;
    __m512 s0 = _mm512_setzero_ps(), s1 = s0, s2 = s0, s3 = s0, q0 = s0, q1 = s0, q2 = s0, q3 = s0;
#define ADD(S, K) { \
        const __m512 v = _mm512_add_ps(_mm512_loadu_ps(x + i + 16 * K), _mm512_loadu_ps(a + i + 16 * K)); \
        _mm512_storeu_ps(x + i + 16 * K, v); \
        S = _mm512_add_ps(S, v); \
    }
#define SQUARE(Q, K) { \
        const __m512 d = _mm512_sub_ps(_mm512_loadu_ps(x + i + 16 * K), mean); \
        Q = _mm512_fmadd_ps(d, d, Q); \
    }
    for (int i = 0; i < whole; i += 64) { ADD(s0, 0) ADD(s1, 1) ADD(s2, 2) ADD(s3, 3) }
    for (int i = whole; i < n; i += 16) {
        const __mmask16 mk = n - i >= 16 ? (__mmask16)0xffff : (__mmask16)((1u << (n - i)) - 1u);
        const __m512 v = _mm512_add_ps(_mm512_maskz_loadu_ps(mk, x + i), _mm512_maskz_loadu_ps(mk, a + i));
        _mm512_mask_storeu_ps(x + i, mk, v);
        s0 = _mm512_add_ps(s0, v);
    }
    const float sum = _mm512_reduce_add_ps(_mm512_add_ps(_mm512_add_ps(s0, s1), _mm512_add_ps(s2, s3)));
    const __m512 mean = _mm512_set1_ps(sum / (float)n);
    for (int i = 0; i < whole; i += 64) { SQUARE(q0, 0) SQUARE(q1, 1) SQUARE(q2, 2) SQUARE(q3, 3) }
    for (int i = whole; i < n; i += 16) {
        const __mmask16 mk = n - i >= 16 ? (__mmask16)0xffff : (__mmask16)((1u << (n - i)) - 1u);
        const __m512 d = _mm512_maskz_sub_ps(mk, _mm512_maskz_loadu_ps(mk, x + i), mean);
        q0 = _mm512_fmadd_ps(d, d, q0);
    }
#undef ADD
#undef SQUARE
    const float var = _mm512_reduce_add_ps(_mm512_add_ps(_mm512_add_ps(q0, q1), _mm512_add_ps(q2, q3))) / (float)n;
    const __m512 inv = _mm512_set1_ps(1 / sqrtf(var + eps));
    for (int i = 0; i < n; i += 16) {
        const __mmask16 mk = n - i >= 16 ? (__mmask16)0xffff : (__mmask16)((1u << (n - i)) - 1u);
        const __m512 y = _mm512_mul_ps(_mm512_sub_ps(_mm512_maskz_loadu_ps(mk, x + i), mean), inv);
        _mm512_mask_storeu_ps(x + i, mk, _mm512_fmadd_ps(y, _mm512_maskz_loadu_ps(mk, w + i), _mm512_maskz_loadu_ps(mk, b + i)));
    }
}
#endif

/* x += a, then the layernorm: the residual sum folded into the mean's
 * pass (the same floats as adding first: gcc -O2 left that loop scalar). */
#ifdef HAVE_X86
__attribute__((target("avx2,fma"))) static void add_avx2(float *x, const float *a, int n) {
    int i = 0;
    for (; i + 8 <= n; i += 8) _mm256_storeu_ps(x + i, _mm256_add_ps(_mm256_loadu_ps(x + i), _mm256_loadu_ps(a + i)));
    for (; i < n; i++) x[i] += a[i];
}
#endif

void bert_add_layernorm(float *x, const float *a, int n, const float *w, const float *b, float eps) {
#ifdef __x86_64__
    if (use_avx512) {
        layernorm_avx512(x, a, n, w, b, eps);
        return;
    }
#endif
#ifdef HAVE_X86
    if (use_avx2) {
        add_avx2(x, a, n);
        layernorm_avx2(x, n, w, b, eps);
        return;
    }
#endif
#ifdef HAVE_NEON
    neon_add_f32(x, a, (uint32_t)n);
#else
    for (int i = 0; i < n; i++) x[i] += a[i];
#endif
    bert_layernorm(x, n, w, b, eps);
}

void bert_layernorm(float *x, int n, const float *w, const float *b, float eps) {
#ifdef HAVE_X86
    if (use_avx2) {
        layernorm_avx2(x, n, w, b, eps);
        return;
    }
#endif
#ifdef HAVE_NEON
    neon_layernorm(x, n, w, b, eps);
#else
    double mean = 0, var = 0;
    for (int i = 0; i < n; i++) mean += x[i];
    mean /= n;
    for (int i = 0; i < n; i++) var += (x[i] - mean) * (x[i] - mean);
    var /= n;
    float inv = (float)(1.0 / sqrt(var + eps));
    for (int i = 0; i < n; i++) x[i] = (float)((x[i] - mean) * inv) * w[i] + b[i];
#endif
}
