/* Coding kernels of the vector cache (vcache.c): see vcache_kern.h. */
#include "vcache_kern.h"

#include <math.h>

#if defined(__x86_64__) || defined(__i386__)
#include <immintrin.h>
#define HAVE_X86 1
#endif

/* Coding one vector runs in two kernels: stat (|x|² in doubles, max |x_j|)
 * and code (the int8 codes for factor f, and |x·rn − codes·inv|²). Any
 * rounding inside them only moves the error a little: the error is
 * measured on the codes actually stored, in doubles, against x·rn with
 * rn = 1/|x| from the double |x|², so the bounds stay rigorous. */
void vc_stat_scalar(const float *x, uint32_t d, double *ss, float *mx) {
    double s = 0;
    float m = 0;
    for (uint32_t j = 0; j < d; j++) {
        s += (double)x[j] * x[j];
        float a = fabsf(x[j]);
        m = a > m ? a : m;
    }
    *ss = s;
    *mx = m;
}

double vc_code_scalar(const float *x, uint32_t d, float f, double rn, double inv, int8_t *c, int lim) {
    double e2 = 0;
    for (uint32_t j = 0; j < d; j++) {
        float t = x[j] * f;
        t = t > (float)lim ? (float)lim : t < (float)-lim ? (float)-lim : t;
        int q = (int)(t + (t >= 0 ? 0.5f : -0.5f));
        q = q > lim ? lim : q < -lim ? -lim : q;
        c[j] = (int8_t)q;
        double e = (double)x[j] * rn - (double)q * inv;
        e2 += e * e;
    }
    return e2;
}

#ifdef HAVE_X86
__attribute__((target("avx2,fma"))) void vc_stat_avx2(const float *x, uint32_t d, double *ss, float *mx) {
    __m256d s0 = _mm256_setzero_pd(), s1 = s0;
    __m256 m = _mm256_setzero_ps();
    const __m256 absmask = _mm256_castsi256_ps(_mm256_set1_epi32(0x7fffffff));
    uint32_t j = 0;
    for (; j + 8 <= d; j += 8) {
        __m256 v = _mm256_loadu_ps(x + j);
        __m256d lo = _mm256_cvtps_pd(_mm256_castps256_ps128(v)), hi = _mm256_cvtps_pd(_mm256_extractf128_ps(v, 1));
        s0 = _mm256_fmadd_pd(lo, lo, s0);
        s1 = _mm256_fmadd_pd(hi, hi, s1);
        m = _mm256_max_ps(_mm256_and_ps(v, absmask), m); /* (a NaN is skipped here; |x|² catches it) */
    }
    double t[4];
    float mm[8];
    _mm256_storeu_pd(t, _mm256_add_pd(s0, s1));
    _mm256_storeu_ps(mm, m);
    double rs;
    float rm;
    vc_stat_scalar(x + j, d - j, &rs, &rm);
    for (int l = 0; l < 8; l++) rm = mm[l] > rm ? mm[l] : rm;
    *ss = t[0] + t[1] + t[2] + t[3] + rs;
    *mx = rm;
}

__attribute__((target("avx2,fma"))) double vc_code_avx2(const float *x, uint32_t d, float f, double rn, double inv,
                                                           int8_t *c, int lim) {
    const __m256 vf = _mm256_set1_ps(f), hi = _mm256_set1_ps((float)lim), lo = _mm256_set1_ps((float)-lim);
    const __m256d vrn = _mm256_set1_pd(rn), vinv = _mm256_set1_pd(inv);
    __m256d e0 = _mm256_setzero_pd(), e1 = e0;
    uint32_t j = 0;
    for (; j + 8 <= d; j += 8) {
        __m256 v = _mm256_loadu_ps(x + j);
        __m256i q = _mm256_cvtps_epi32(_mm256_min_ps(_mm256_max_ps(_mm256_mul_ps(v, vf), lo), hi));
        __m128i ql = _mm256_castsi256_si128(q), qh = _mm256_extracti128_si256(q, 1);
        __m128i q16 = _mm_packs_epi32(ql, qh);
        _mm_storel_epi64((__m128i *)(c + j), _mm_packs_epi16(q16, q16));
        __m256d xl = _mm256_cvtps_pd(_mm256_castps256_ps128(v)), xh = _mm256_cvtps_pd(_mm256_extractf128_ps(v, 1));
        __m256d dl = _mm256_fnmadd_pd(_mm256_cvtepi32_pd(ql), vinv, _mm256_mul_pd(xl, vrn));
        __m256d dh = _mm256_fnmadd_pd(_mm256_cvtepi32_pd(qh), vinv, _mm256_mul_pd(xh, vrn));
        e0 = _mm256_fmadd_pd(dl, dl, e0);
        e1 = _mm256_fmadd_pd(dh, dh, e1);
    }
    double t[4];
    _mm256_storeu_pd(t, _mm256_add_pd(e0, e1));
    return t[0] + t[1] + t[2] + t[3] + vc_code_scalar(x + j, d - j, f, rn, inv, c + j, lim);
}
#endif
