#include "neon.h"

#ifdef HAVE_NEON

#include <math.h>

#ifdef NEON_MODEL
#include "../unittests/neon_model.h"
#else
#include <arm_neon.h>
#if defined(__linux__)
#include <sys/auxv.h>
#elif defined(__APPLE__)
#include <sys/sysctl.h>
#endif
#endif

/* ---- distances ---- */

/* The four lanes of v added to two double lanes. */
static inline float64x2_t add_wide(float64x2_t acc, float32x4_t v) {
    acc = vaddq_f64(acc, vcvt_f64_f32(vget_low_f32(v)));
    return vaddq_f64(acc, vcvt_high_f64_f32(v));
}

double neon_l2sq(const float *a, const float *b, uint32_t n) {
    float64x2_t acc = vdupq_n_f64(0);
    uint32_t i = 0;
    for (; i + 32 <= n; i += 32) {
        float32x4_t s0 = vdupq_n_f32(0), s1 = s0;
        for (int k = 0; k < 32; k += 8) {
            float32x4_t d0 = vsubq_f32(vld1q_f32(a + i + k), vld1q_f32(b + i + k));
            float32x4_t d1 = vsubq_f32(vld1q_f32(a + i + k + 4), vld1q_f32(b + i + k + 4));
            s0 = vfmaq_f32(s0, d0, d0);
            s1 = vfmaq_f32(s1, d1, d1);
        }
        acc = add_wide(add_wide(acc, s0), s1);
    }
    double r = vaddvq_f64(acc);
    for (; i < n; i++) {
        double d = (double)a[i] - (double)b[i];
        r += d * d;
    }
    return r;
}

void neon_cos3(const float *a, const float *b, uint32_t n, double out[3]) {
    float64x2_t dd = vdupq_n_f64(0), da = dd, db = dd;
    uint32_t i = 0;
    for (; i + 32 <= n; i += 32) {
        float32x4_t d0 = vdupq_n_f32(0), d1 = d0, a0 = d0, a1 = d0, b0 = d0, b1 = d0;
        for (int k = 0; k < 32; k += 8) {
            float32x4_t va = vld1q_f32(a + i + k), vb = vld1q_f32(b + i + k);
            float32x4_t wa = vld1q_f32(a + i + k + 4), wb = vld1q_f32(b + i + k + 4);
            d0 = vfmaq_f32(d0, va, vb);
            d1 = vfmaq_f32(d1, wa, wb);
            a0 = vfmaq_f32(a0, va, va);
            a1 = vfmaq_f32(a1, wa, wa);
            b0 = vfmaq_f32(b0, vb, vb);
            b1 = vfmaq_f32(b1, wb, wb);
        }
        dd = add_wide(add_wide(dd, d0), d1);
        da = add_wide(add_wide(da, a0), a1);
        db = add_wide(add_wide(db, b0), b1);
    }
    out[0] = vaddvq_f64(dd);
    out[1] = vaddvq_f64(da);
    out[2] = vaddvq_f64(db);
    for (; i < n; i++) {
        out[0] += (double)a[i] * (double)b[i];
        out[1] += (double)a[i] * (double)a[i];
        out[2] += (double)b[i] * (double)b[i];
    }
}

/* ---- f32 products ---- */

float neon_dot(const float *a, const float *b, uint32_t n) {
    float32x4_t s0 = vdupq_n_f32(0), s1 = s0, s2 = s0, s3 = s0;
    uint32_t i = 0;
    for (; i + 16 <= n; i += 16) {
        s0 = vfmaq_f32(s0, vld1q_f32(a + i), vld1q_f32(b + i));
        s1 = vfmaq_f32(s1, vld1q_f32(a + i + 4), vld1q_f32(b + i + 4));
        s2 = vfmaq_f32(s2, vld1q_f32(a + i + 8), vld1q_f32(b + i + 8));
        s3 = vfmaq_f32(s3, vld1q_f32(a + i + 12), vld1q_f32(b + i + 12));
    }
    for (; i + 4 <= n; i += 4) s0 = vfmaq_f32(s0, vld1q_f32(a + i), vld1q_f32(b + i));
    float r = vaddvq_f32(vaddq_f32(vaddq_f32(s0, s1), vaddq_f32(s2, s3)));
    for (; i < n; i++) r += a[i] * b[i];
    return r;
}

void neon_dot4(const float *x, const float *const c[4], uint32_t n, float out[4]) {
    float32x4_t s[4][2];
    for (int j = 0; j < 4; j++) s[j][0] = s[j][1] = vdupq_n_f32(0);
    uint32_t i = 0;
    for (; i + 8 <= n; i += 8) {
        float32x4_t v0 = vld1q_f32(x + i), v1 = vld1q_f32(x + i + 4);
        s[0][0] = vfmaq_f32(s[0][0], v0, vld1q_f32(c[0] + i));
        s[0][1] = vfmaq_f32(s[0][1], v1, vld1q_f32(c[0] + i + 4));
        s[1][0] = vfmaq_f32(s[1][0], v0, vld1q_f32(c[1] + i));
        s[1][1] = vfmaq_f32(s[1][1], v1, vld1q_f32(c[1] + i + 4));
        s[2][0] = vfmaq_f32(s[2][0], v0, vld1q_f32(c[2] + i));
        s[2][1] = vfmaq_f32(s[2][1], v1, vld1q_f32(c[2] + i + 4));
        s[3][0] = vfmaq_f32(s[3][0], v0, vld1q_f32(c[3] + i));
        s[3][1] = vfmaq_f32(s[3][1], v1, vld1q_f32(c[3] + i + 4));
    }
    for (int j = 0; j < 4; j++) {
        out[j] = vaddvq_f32(vaddq_f32(s[j][0], s[j][1]));
        for (uint32_t k = i; k < n; k++) out[j] += x[k] * c[j][k];
    }
}

void neon_add_f64(double *a, const float *x, uint32_t n) {
    uint32_t i = 0;
    for (; i + 4 <= n; i += 4) {
        float32x4_t v = vld1q_f32(x + i);
        vst1q_f64(a + i, vaddq_f64(vld1q_f64(a + i), vcvt_f64_f32(vget_low_f32(v))));
        vst1q_f64(a + i + 2, vaddq_f64(vld1q_f64(a + i + 2), vcvt_high_f64_f32(v)));
    }
    for (; i < n; i++) a[i] += x[i];
}

void neon_add_f32(float *a, const float *x, uint32_t n) {
    uint32_t i = 0;
    for (; i + 4 <= n; i += 4) vst1q_f32(a + i, vaddq_f32(vld1q_f32(a + i), vld1q_f32(x + i)));
    for (; i < n; i++) a[i] += x[i];
}

/* ---- int8 codes ---- */

/* (each 32-bit lane adds up at most 4096 / 16 products of 32767 × 127) */
int64_t neon_dot_i16_i8(const int16_t *q, const int8_t *c, uint32_t n) {
    int32x4_t s0 = vdupq_n_s32(0), s1 = s0, s2 = s0, s3 = s0;
    uint32_t i = 0;
    for (; i + 16 <= n; i += 16) {
        int8x16_t v = vld1q_s8(c + i);
        int16x8_t lo = vmovl_s8(vget_low_s8(v)), hi = vmovl_high_s8(v);
        int16x8_t q0 = vld1q_s16(q + i), q1 = vld1q_s16(q + i + 8);
        s0 = vmlal_s16(s0, vget_low_s16(q0), vget_low_s16(lo));
        s1 = vmlal_high_s16(s1, q0, lo);
        s2 = vmlal_s16(s2, vget_low_s16(q1), vget_low_s16(hi));
        s3 = vmlal_high_s16(s3, q1, hi);
    }
    int64_t s = vaddlvq_s32(s0) + vaddlvq_s32(s1) + vaddlvq_s32(s2) + vaddlvq_s32(s3);
    for (; i < n; i++) s += (int32_t)q[i] * c[i];
    return s;
}

bool neon_has_sdot(void) {
#if !defined(NEON_SDOT)
    return false;
#elif NEON_SDOT == 1 || defined(__APPLE__)
    return true;
#elif defined(__linux__)
    return (getauxval(AT_HWCAP) & (1u << 20)) != 0; /* HWCAP_ASIMDDP */
#else
    return false;
#endif
}

#if NEON_I8MM == 2 || NEON_BF16 == 2
/* Whether the processor has an extension: its bit in Linux's AT_HWCAP2, its name for macOS. */
static bool has_extension(unsigned bit, const char *name) {
#if defined(__linux__)
    (void)name;
    return (getauxval(AT_HWCAP2) & (1u << bit)) != 0;
#elif defined(__APPLE__)
    int there = 0;
    size_t n = sizeof there;
    (void)bit;
    return sysctlbyname(name, &there, &n, NULL, 0) == 0 && there;
#else
    return (void)bit, (void)name, false;
#endif
}
#endif

bool neon_has_i8mm(void) {
#if !defined(NEON_I8MM)
    return false;
#elif NEON_I8MM == 1
    return true;
#else
    return has_extension(13, "hw.optional.arm.FEAT_I8MM");
#endif
}

bool neon_has_bf16(void) {
#if !defined(NEON_BF16)
    return false;
#elif NEON_BF16 == 1
    return true;
#else
    return has_extension(14, "hw.optional.arm.FEAT_BF16");
#endif
}

#ifndef NEON_SDOT
int64_t neon_dot_split(const int8_t *h, const int8_t *l, const int8_t *c, uint32_t n) {
    int64_t s = 0;
    for (uint32_t i = 0; i < n; i++) s += (256 * (int32_t)h[i] + l[i]) * c[i];
    return s;
}
#else
/* (a lane adds up at most 4096 / 16 · 4 products of 128 × 127) */
NEON_SDOT_FN int64_t neon_dot_split(const int8_t *h, const int8_t *l, const int8_t *c, uint32_t n) {
    int32x4_t h0 = vdupq_n_s32(0), h1 = h0, l0 = h0, l1 = h0;
    uint32_t i = 0;
    for (; i + 32 <= n; i += 32) {
        int8x16_t c0 = vld1q_s8(c + i), c1 = vld1q_s8(c + i + 16);
        h0 = vdotq_s32(h0, vld1q_s8(h + i), c0);
        h1 = vdotq_s32(h1, vld1q_s8(h + i + 16), c1);
        l0 = vdotq_s32(l0, vld1q_s8(l + i), c0);
        l1 = vdotq_s32(l1, vld1q_s8(l + i + 16), c1);
    }
    for (; i + 16 <= n; i += 16) {
        int8x16_t c0 = vld1q_s8(c + i);
        h0 = vdotq_s32(h0, vld1q_s8(h + i), c0);
        l0 = vdotq_s32(l0, vld1q_s8(l + i), c0);
    }
    int64_t s = 256 * vaddlvq_s32(vaddq_s32(h0, h1)) + vaddlvq_s32(vaddq_s32(l0, l1));
    for (; i < n; i++) s += (256 * (int32_t)h[i] + l[i]) * c[i];
    return s;
}
#endif

void neon_stat(const float *x, uint32_t d, double *ss, float *mx) {
    float64x2_t s0 = vdupq_n_f64(0), s1 = s0;
    float32x4_t m = vdupq_n_f32(0);
    uint32_t j = 0;
    for (; j + 4 <= d; j += 4) {
        float32x4_t v = vld1q_f32(x + j);
        float64x2_t lo = vcvt_f64_f32(vget_low_f32(v)), hi = vcvt_high_f64_f32(v);
        s0 = vfmaq_f64(s0, lo, lo);
        s1 = vfmaq_f64(s1, hi, hi);
        m = vmaxnmq_f32(m, vabsq_f32(v)); /* (a NaN is skipped here; |x|² catches it) */
    }
    double s = vaddvq_f64(vaddq_f64(s0, s1));
    float r = vmaxvq_f32(m);
    for (; j < d; j++) {
        s += (double)x[j] * x[j];
        float a = fabsf(x[j]);
        r = a > r ? a : r;
    }
    *ss = s;
    *mx = r;
}

double neon_code(const float *x, uint32_t d, float f, double rn, double inv, int8_t *c, int lim) {
    const float32x4_t vf = vdupq_n_f32(f), hi = vdupq_n_f32((float)lim), lo = vdupq_n_f32((float)-lim);
    const float64x2_t vrn = vdupq_n_f64(rn), vinv = vdupq_n_f64(inv);
    float64x2_t e0 = vdupq_n_f64(0), e1 = e0;
    uint32_t j = 0;
    for (; j + 8 <= d; j += 8) {
        int32x4_t q[2];
        for (int k = 0; k < 2; k++) {
            float32x4_t v = vld1q_f32(x + j + 4 * k);
            q[k] = vcvtnq_s32_f32(vminq_f32(vmaxq_f32(vmulq_f32(v, vf), lo), hi));
            float32x4_t qf = vcvtq_f32_s32(q[k]); /* (exact: small integers) */
            float64x2_t d0 = vfmsq_f64(vmulq_f64(vcvt_f64_f32(vget_low_f32(v)), vrn), vcvt_f64_f32(vget_low_f32(qf)), vinv);
            float64x2_t d1 = vfmsq_f64(vmulq_f64(vcvt_high_f64_f32(v), vrn), vcvt_high_f64_f32(qf), vinv);
            e0 = vfmaq_f64(e0, d0, d0);
            e1 = vfmaq_f64(e1, d1, d1);
        }
        vst1_s8(c + j, vmovn_s16(vcombine_s16(vmovn_s32(q[0]), vmovn_s32(q[1]))));
    }
    double e2 = vaddvq_f64(vaddq_f64(e0, e1));
    for (; j < d; j++) {
        float t = x[j] * f;
        t = t > (float)lim ? (float)lim : t < (float)-lim ? (float)-lim : t;
        int q = (int)(t + (t >= 0 ? 0.5f : -0.5f));
        c[j] = (int8_t)(q > lim ? lim : q < -lim ? -lim : q);
        double e = (double)x[j] * rn - (double)c[j] * inv;
        e2 += e * e;
    }
    return e2;
}

/* ---- text models ---- */

/* 4 tokens × 4 outputs per block (16 sums, 4 weights and a value in the 32
 * registers); in is a multiple of 4. */
static void block44(const float *X, const float *W, int in, const float *b, float *Y, int out) {
    float32x4_t s[4][4];
    for (int t = 0; t < 4; t++) {
        for (int o = 0; o < 4; o++) s[t][o] = vdupq_n_f32(0);
    }
    const float *w0 = W, *w1 = W + in, *w2 = w1 + in, *w3 = w2 + in;
    const float *x0 = X, *x1 = X + in, *x2 = x1 + in, *x3 = x2 + in;
    for (int k = 0; k < in; k += 4) {
        float32x4_t a = vld1q_f32(w0 + k), c = vld1q_f32(w1 + k), d = vld1q_f32(w2 + k), e = vld1q_f32(w3 + k);
        float32x4_t x = vld1q_f32(x0 + k);
        s[0][0] = vfmaq_f32(s[0][0], x, a);
        s[0][1] = vfmaq_f32(s[0][1], x, c);
        s[0][2] = vfmaq_f32(s[0][2], x, d);
        s[0][3] = vfmaq_f32(s[0][3], x, e);
        x = vld1q_f32(x1 + k);
        s[1][0] = vfmaq_f32(s[1][0], x, a);
        s[1][1] = vfmaq_f32(s[1][1], x, c);
        s[1][2] = vfmaq_f32(s[1][2], x, d);
        s[1][3] = vfmaq_f32(s[1][3], x, e);
        x = vld1q_f32(x2 + k);
        s[2][0] = vfmaq_f32(s[2][0], x, a);
        s[2][1] = vfmaq_f32(s[2][1], x, c);
        s[2][2] = vfmaq_f32(s[2][2], x, d);
        s[2][3] = vfmaq_f32(s[2][3], x, e);
        x = vld1q_f32(x3 + k);
        s[3][0] = vfmaq_f32(s[3][0], x, a);
        s[3][1] = vfmaq_f32(s[3][1], x, c);
        s[3][2] = vfmaq_f32(s[3][2], x, d);
        s[3][3] = vfmaq_f32(s[3][3], x, e);
    }
    for (int t = 0; t < 4; t++) {
        /* the four outputs' sums at once */
        float32x4_t p = vpaddq_f32(s[t][0], s[t][1]), q = vpaddq_f32(s[t][2], s[t][3]);
        vst1q_f32(Y + (size_t)t * (size_t)out, vaddq_f32(vld1q_f32(b), vpaddq_f32(p, q)));
    }
}

void neon_linear(const float *X, int T, int in, const float *W, const float *b, int out, int o0, int o1, float *Y) {
    size_t n = (size_t)in, m = (size_t)out;
    int t = 0;
    for (; in % 4 == 0 && t + 4 <= T; t += 4) {
        int o = o0;
        for (; o + 4 <= o1; o += 4) block44(X + (size_t)t * n, W + (size_t)o * n, in, b + o, Y + (size_t)t * m + o, out);
        for (; o < o1; o++) {
            for (int r = t; r < t + 4; r++) {
                Y[(size_t)r * m + (size_t)o] = b[o] + neon_dot(X + (size_t)r * n, W + (size_t)o * n, (uint32_t)in);
            }
        }
    }
    for (; t < T; t++) {
        for (int o = o0; o < o1; o++) {
            Y[(size_t)t * m + (size_t)o] = b[o] + neon_dot(X + (size_t)t * n, W + (size_t)o * n, (uint32_t)in);
        }
    }
}

void neon_axpy(float *restrict c, const float *restrict v, float p, int n) {
    int d = 0;
    for (; d + 4 <= n; d += 4) vst1q_f32(c + d, vfmaq_n_f32(vld1q_f32(c + d), vld1q_f32(v + d), p));
    for (; d < n; d++) c[d] += p * v[d];
}

/* e^x for x ≤ 0 (clamped at −87), as exp_neg_avx2 (bert_ops.c). */
static inline float32x4_t exp_neg(float32x4_t x) {
    x = vmaxq_f32(x, vdupq_n_f32(-87.0f));
    float32x4_t fx = vrndmq_f32(vfmaq_f32(vdupq_n_f32(0.5f), x, vdupq_n_f32(1.44269504088896341f)));
    x = vfmsq_f32(x, fx, vdupq_n_f32(0.693359375f));
    x = vfmsq_f32(x, fx, vdupq_n_f32(-2.12194440e-4f));
    float32x4_t y = vdupq_n_f32(1.9875691500e-4f);
    y = vfmaq_f32(vdupq_n_f32(1.3981999507e-3f), y, x);
    y = vfmaq_f32(vdupq_n_f32(8.3334519073e-3f), y, x);
    y = vfmaq_f32(vdupq_n_f32(4.1665795894e-2f), y, x);
    y = vfmaq_f32(vdupq_n_f32(1.6666665459e-1f), y, x);
    y = vfmaq_f32(vdupq_n_f32(5.0000001201e-1f), y, x);
    y = vfmaq_f32(vaddq_f32(x, vdupq_n_f32(1.0f)), y, vmulq_f32(x, x));
    int32x4_t e = vshlq_n_s32(vaddq_s32(vcvtnq_s32_f32(fx), vdupq_n_s32(127)), 23);
    return vmulq_f32(y, vreinterpretq_f32_s32(e));
}

/* x/2 · (1 + erf(x/√2)) by Abramowitz–Stegun 7.1.26, as gelu_avx2. */
void neon_gelu(float *v, size_t n) {
    const float32x4_t one = vdupq_n_f32(1.0f);
    size_t k = 0;
    for (; k + 4 <= n; k += 4) {
        float32x4_t x = vld1q_f32(v + k), z = vmulq_f32(x, vdupq_n_f32(0.70710678118654752f)), az = vabsq_f32(z);
        float32x4_t t = vdivq_f32(one, vfmaq_f32(one, az, vdupq_n_f32(0.3275911f)));
        float32x4_t p = vdupq_n_f32(1.061405429f);
        p = vfmaq_f32(vdupq_n_f32(-1.453152027f), p, t);
        p = vfmaq_f32(vdupq_n_f32(1.421413741f), p, t);
        p = vfmaq_f32(vdupq_n_f32(-0.284496736f), p, t);
        p = vfmaq_f32(vdupq_n_f32(0.254829592f), p, t);
        p = vmulq_f32(p, t);
        float32x4_t erf_abs = vfmsq_f32(one, p, exp_neg(vnegq_f32(vmulq_f32(az, az))));
        float32x4_t erf = vbslq_f32(vdupq_n_u32(0x80000000u), z, erf_abs); /* z's sign */
        vst1q_f32(v + k, vmulq_f32(vmulq_f32(vdupq_n_f32(0.5f), x), vaddq_f32(one, erf)));
    }
    for (; k < n; k++) v[k] = 0.5f * v[k] * (1.0f + erff(v[k] * 0.70710678118654752f));
}

void neon_layernorm(float *x, int n, const float *w, const float *b, float eps) {
    float64x2_t s0 = vdupq_n_f64(0), s1 = s0;
    int i = 0;
    for (; i + 4 <= n; i += 4) {
        float32x4_t v = vld1q_f32(x + i);
        s0 = vaddq_f64(s0, vcvt_f64_f32(vget_low_f32(v)));
        s1 = vaddq_f64(s1, vcvt_high_f64_f32(v));
    }
    double mean = vaddvq_f64(vaddq_f64(s0, s1));
    for (int j = i; j < n; j++) mean += x[j];
    mean /= n;
    const float64x2_t m = vdupq_n_f64(mean);
    s0 = s1 = vdupq_n_f64(0);
    for (i = 0; i + 4 <= n; i += 4) {
        float32x4_t v = vld1q_f32(x + i);
        float64x2_t d0 = vsubq_f64(vcvt_f64_f32(vget_low_f32(v)), m), d1 = vsubq_f64(vcvt_high_f64_f32(v), m);
        s0 = vfmaq_f64(s0, d0, d0);
        s1 = vfmaq_f64(s1, d1, d1);
    }
    double var = vaddvq_f64(vaddq_f64(s0, s1));
    for (int j = i; j < n; j++) var += (x[j] - mean) * (x[j] - mean);
    var /= n;
    float inv = (float)(1.0 / sqrt(var + eps));
    const float32x4_t vi = vdupq_n_f32(inv), vm = vdupq_n_f32((float)mean);
    for (i = 0; i + 4 <= n; i += 4) {
        float32x4_t y = vmulq_f32(vsubq_f32(vld1q_f32(x + i), vm), vi);
        vst1q_f32(x + i, vfmaq_f32(vld1q_f32(b + i), y, vld1q_f32(w + i)));
    }
    for (; i < n; i++) x[i] = (float)((x[i] - mean) * inv) * w[i] + b[i];
}

/* ---- text ---- */

uint32_t neon_short_rows(const uint8_t *count, const uint16_t *len, const uint8_t lo[16], const uint8_t hi[16]) {
    const uint8x16_t c = vld1q_u8(count), at = vminq_u8(c, vdupq_n_u8(15));
    const uint8x16_t l = vqtbl1q_u8(vld1q_u8(lo), at), h = vqtbl1q_u8(vld1q_u8(hi), at);
    const uint16x8_t m0 = vcleq_u16(vld1q_u16(len), vreinterpretq_u16_u8(vzip1q_u8(l, h)));
    const uint16x8_t m1 = vcleq_u16(vld1q_u16(len + 8), vreinterpretq_u16_u8(vzip2q_u8(l, h)));
    /* a byte per row, then its bit, added up per half */
    const uint8x16_t m = vandq_u8(vcombine_u8(vmovn_u16(m0), vmovn_u16(m1)), vtstq_u8(c, c));
    static const uint8_t bit[16] = {1, 2, 4, 8, 16, 32, 64, 128, 1, 2, 4, 8, 16, 32, 64, 128};
    const uint8x16_t b = vandq_u8(m, vld1q_u8(bit));
    return (uint32_t)vaddv_u8(vget_low_u8(b)) | (uint32_t)vaddv_u8(vget_high_u8(b)) << 8;
}

size_t neon_next_special(const char *s, size_t i, size_t n) {
    static const char set[7] = {';', '\'', '"', '`', '[', '-', '/'};
    for (; i + 16 <= n; i += 16) {
        uint8x16_t v = vld1q_u8((const uint8_t *)s + i), m = vdupq_n_u8(0);
        for (int k = 0; k < 7; k++) m = vorrq_u8(m, vceqq_u8(v, vdupq_n_u8((uint8_t)set[k])));
        /* four bits per byte */
        uint64_t bits = vget_lane_u64(vreinterpret_u64_u8(vshrn_n_u16(vreinterpretq_u16_u8(m), 4)), 0);
        if (bits) return i + (size_t)(__builtin_ctzll(bits) / 4);
    }
    return i;
}

#else
typedef int neon_unused; /* (a source file needs a declaration) */
#endif
