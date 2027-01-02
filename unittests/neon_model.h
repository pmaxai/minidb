/* The NEON intrinsics neon.c, mat8_neon.c, mat8_i8mm.c and neon_attention.c
 * and others use, in plain C, so that their kernels can be tested on other
 * processors (test_neon.c, test_mat8.c, test_mat8_i8mm.c, test_ivf_neon.c;
 * tools/arm64.sh: all at once). */
#ifndef NEON_MODEL_H
#define NEON_MODEL_H

#include <math.h>
#include <stdint.h>
#include <string.h>

typedef struct { float v[4]; } float32x4_t;
typedef struct { float v[2]; } float32x2_t;
typedef struct { double v[2]; } float64x2_t;
typedef struct { int32_t v[4]; } int32x4_t;
typedef struct { uint32_t v[4]; } uint32x4_t;
typedef struct { int16_t v[8]; } int16x8_t;
typedef struct { int16_t v[4]; } int16x4_t;
typedef struct { uint16_t v[8]; } uint16x8_t;
typedef struct { int8_t v[16]; } int8x16_t;
typedef struct { int8_t v[8]; } int8x8_t;
typedef struct { uint8_t v[16]; } uint8x16_t;
typedef struct { uint8_t v[8]; } uint8x8_t;
typedef struct { uint64_t v[1]; } uint64x1_t;

#define M static inline __attribute__((unused))
#define EACH(n) for (int i = 0; i < (n); i++)

M float32x4_t vdupq_n_f32(float x) { float32x4_t r; EACH(4) r.v[i] = x; return r; }
M float64x2_t vdupq_n_f64(double x) { float64x2_t r; EACH(2) r.v[i] = x; return r; }
M int32x4_t vdupq_n_s32(int32_t x) { int32x4_t r; EACH(4) r.v[i] = x; return r; }
M uint32x4_t vdupq_n_u32(uint32_t x) { uint32x4_t r; EACH(4) r.v[i] = x; return r; }
M uint8x16_t vdupq_n_u8(uint8_t x) { uint8x16_t r; EACH(16) r.v[i] = x; return r; }
#define LOAD(name, T, E) M T name(const E *p) { T r; memcpy(&r, p, sizeof r); return r; }
LOAD(vld1q_f32, float32x4_t, float)
LOAD(vld1q_f64, float64x2_t, double)
LOAD(vld1q_s8, int8x16_t, int8_t)
LOAD(vld1q_s16, int16x8_t, int16_t)
LOAD(vld1q_u8, uint8x16_t, uint8_t)
M void vst1q_f32(float *p, float32x4_t a) { memcpy(p, &a, sizeof a); }
M void vst1q_f64(double *p, float64x2_t a) { memcpy(p, &a, sizeof a); }
M void vst1_s8(int8_t *p, int8x8_t a) { memcpy(p, &a, sizeof a); }

#define OP2(name, T, n, expr) M T name(T a, T b) { T r; EACH(n) r.v[i] = (expr); return r; }
OP2(vaddq_f32, float32x4_t, 4, a.v[i] + b.v[i])
OP2(vsubq_f32, float32x4_t, 4, a.v[i] - b.v[i])
OP2(vmulq_f32, float32x4_t, 4, a.v[i] * b.v[i])
OP2(vdivq_f32, float32x4_t, 4, a.v[i] / b.v[i])
OP2(vminq_f32, float32x4_t, 4, fminf(a.v[i], b.v[i]))
OP2(vmaxq_f32, float32x4_t, 4, fmaxf(a.v[i], b.v[i]))
OP2(vmaxnmq_f32, float32x4_t, 4, fmaxf(a.v[i], b.v[i]))
OP2(vaddq_f64, float64x2_t, 2, a.v[i] + b.v[i])
OP2(vsubq_f64, float64x2_t, 2, a.v[i] - b.v[i])
OP2(vmulq_f64, float64x2_t, 2, a.v[i] * b.v[i])
OP2(vaddq_s32, int32x4_t, 4, a.v[i] + b.v[i])
OP2(vorrq_u8, uint8x16_t, 16, a.v[i] | b.v[i])
OP2(vceqq_u8, uint8x16_t, 16, a.v[i] == b.v[i] ? 0xFF : 0)
M float32x4_t vpaddq_f32(float32x4_t a, float32x4_t b) {
    float32x4_t r = {{a.v[0] + a.v[1], a.v[2] + a.v[3], b.v[0] + b.v[1], b.v[2] + b.v[3]}};
    return r;
}
M float32x4_t vfmaq_f32(float32x4_t a, float32x4_t b, float32x4_t c) { EACH(4) a.v[i] = fmaf(b.v[i], c.v[i], a.v[i]); return a; }
M float32x4_t vfmaq_n_f32(float32x4_t a, float32x4_t b, float c) { EACH(4) a.v[i] = fmaf(b.v[i], c, a.v[i]); return a; }
M float32x4_t vfmsq_f32(float32x4_t a, float32x4_t b, float32x4_t c) { EACH(4) a.v[i] = fmaf(-b.v[i], c.v[i], a.v[i]); return a; }
M float64x2_t vfmaq_f64(float64x2_t a, float64x2_t b, float64x2_t c) { EACH(2) a.v[i] = fma(b.v[i], c.v[i], a.v[i]); return a; }
M float64x2_t vfmsq_f64(float64x2_t a, float64x2_t b, float64x2_t c) { EACH(2) a.v[i] = fma(-b.v[i], c.v[i], a.v[i]); return a; }
M float32x4_t vabsq_f32(float32x4_t a) { EACH(4) a.v[i] = fabsf(a.v[i]); return a; }
M float32x4_t vnegq_f32(float32x4_t a) { EACH(4) a.v[i] = -a.v[i]; return a; }
M float32x4_t vrndmq_f32(float32x4_t a) { EACH(4) a.v[i] = floorf(a.v[i]); return a; }
M float vaddvq_f32(float32x4_t a) { return (a.v[0] + a.v[1]) + (a.v[2] + a.v[3]); }
M double vaddvq_f64(float64x2_t a) { return a.v[0] + a.v[1]; }
M float vmaxvq_f32(float32x4_t a) { return fmaxf(fmaxf(a.v[0], a.v[1]), fmaxf(a.v[2], a.v[3])); }
M int64_t vaddlvq_s32(int32x4_t a) { return (int64_t)a.v[0] + a.v[1] + a.v[2] + a.v[3]; }
M float32x2_t vget_low_f32(float32x4_t a) { float32x2_t r = {{a.v[0], a.v[1]}}; return r; }
M float64x2_t vcvt_f64_f32(float32x2_t a) { float64x2_t r = {{a.v[0], a.v[1]}}; return r; }
M float64x2_t vcvt_high_f64_f32(float32x4_t a) { float64x2_t r = {{a.v[2], a.v[3]}}; return r; }
M int32x4_t vcvtnq_s32_f32(float32x4_t a) { int32x4_t r; EACH(4) r.v[i] = (int32_t)nearbyintf(a.v[i]); return r; }
M float32x4_t vcvtq_f32_s32(int32x4_t a) { float32x4_t r; EACH(4) r.v[i] = (float)a.v[i]; return r; }
M int8x8_t vget_low_s8(int8x16_t a) { int8x8_t r; EACH(8) r.v[i] = a.v[i]; return r; }
M int16x4_t vget_low_s16(int16x8_t a) { int16x4_t r; EACH(4) r.v[i] = a.v[i]; return r; }
M int16x8_t vmovl_s8(int8x8_t a) { int16x8_t r; EACH(8) r.v[i] = a.v[i]; return r; }
M int16x8_t vmovl_high_s8(int8x16_t a) { int16x8_t r; EACH(8) r.v[i] = a.v[i + 8]; return r; }
M int32x4_t vmlal_s16(int32x4_t a, int16x4_t b, int16x4_t c) { EACH(4) a.v[i] += (int32_t)b.v[i] * c.v[i]; return a; }
M int32x4_t vmlal_high_s16(int32x4_t a, int16x8_t b, int16x8_t c) { EACH(4) a.v[i] += (int32_t)b.v[i + 4] * c.v[i + 4]; return a; }
M int32x4_t vdotq_s32(int32x4_t a, int8x16_t b, int8x16_t c) { EACH(16) a.v[i / 4] += b.v[i] * c.v[i]; return a; }
M int16x4_t vmovn_s32(int32x4_t a) { int16x4_t r; EACH(4) r.v[i] = (int16_t)a.v[i]; return r; }
M int8x8_t vmovn_s16(int16x8_t a) { int8x8_t r; EACH(8) r.v[i] = (int8_t)a.v[i]; return r; }
M int16x8_t vcombine_s16(int16x4_t a, int16x4_t b) { int16x8_t r; EACH(8) r.v[i] = i < 4 ? a.v[i] : b.v[i - 4]; return r; }
M float32x4_t vreinterpretq_f32_s32(int32x4_t a) { float32x4_t r; memcpy(&r, &a, 16); return r; }
M uint16x8_t vreinterpretq_u16_u8(uint8x16_t a) { uint16x8_t r; memcpy(&r, &a, 16); return r; }
M uint64x1_t vreinterpret_u64_u8(uint8x8_t a) { uint64x1_t r; memcpy(&r, &a, 8); return r; }
#define vget_lane_u64(a, k) ((a).v[k])
#define vshlq_n_s32(a, k) shl_model(a, k)
M int32x4_t shl_model(int32x4_t a, int k) { EACH(4) a.v[i] = (int32_t)((uint32_t)a.v[i] << k); return a; }
#define vshrn_n_u16(a, k) shrn_model(a, k)
M uint8x8_t shrn_model(uint16x8_t a, int k) { uint8x8_t r; EACH(8) r.v[i] = (uint8_t)(a.v[i] >> k); return r; }
M uint8x16_t vminq_u8(uint8x16_t a, uint8x16_t b) { EACH(16) a.v[i] = a.v[i] < b.v[i] ? a.v[i] : b.v[i]; return a; }
M uint8x16_t vandq_u8(uint8x16_t a, uint8x16_t b) { EACH(16) a.v[i] &= b.v[i]; return a; }
M uint8x16_t vtstq_u8(uint8x16_t a, uint8x16_t b) { EACH(16) a.v[i] = a.v[i] & b.v[i] ? 255 : 0; return a; }
M uint8x16_t vqtbl1q_u8(uint8x16_t t, uint8x16_t at) { EACH(16) at.v[i] = at.v[i] < 16 ? t.v[at.v[i]] : 0; return at; }
M uint8x16_t vzip1q_u8(uint8x16_t a, uint8x16_t b) { uint8x16_t r; EACH(16) r.v[i] = i % 2 ? b.v[i / 2] : a.v[i / 2]; return r; }
M uint8x16_t vzip2q_u8(uint8x16_t a, uint8x16_t b) { uint8x16_t r; EACH(16) r.v[i] = i % 2 ? b.v[8 + i / 2] : a.v[8 + i / 2]; return r; }
M uint16x8_t vld1q_u16(const uint16_t *p) { uint16x8_t r; memcpy(&r, p, 16); return r; }
M uint16x8_t vcleq_u16(uint16x8_t a, uint16x8_t b) { EACH(8) a.v[i] = a.v[i] <= b.v[i] ? 65535 : 0; return a; }
M uint8x8_t vmovn_u16(uint16x8_t a) { uint8x8_t r; EACH(8) r.v[i] = (uint8_t)a.v[i]; return r; }
M uint8x16_t vcombine_u8(uint8x8_t a, uint8x8_t b) { uint8x16_t r; EACH(16) r.v[i] = i < 8 ? a.v[i] : b.v[i - 8]; return r; }
M uint8x8_t vget_low_u8(uint8x16_t a) { uint8x8_t r; EACH(8) r.v[i] = a.v[i]; return r; }
M uint8x8_t vget_high_u8(uint8x16_t a) { uint8x8_t r; EACH(8) r.v[i] = a.v[i + 8]; return r; }
M uint8_t vaddv_u8(uint8x8_t a) { uint8_t s = 0; EACH(8) s = (uint8_t)(s + a.v[i]); return s; }
M float32x4_t vbslq_f32(uint32x4_t m, float32x4_t a, float32x4_t b) {
    uint32_t x[4], y[4];
    memcpy(x, &a, 16);
    memcpy(y, &b, 16);
    EACH(4) x[i] = (x[i] & m.v[i]) | (y[i] & ~m.v[i]);
    memcpy(&a, x, 16);
    return a;
}

/* mat8_neon.c */
typedef struct { uint16_t v[4]; } uint16x4_t;
LOAD(vld1q_s32, int32x4_t, int32_t)
M void vst1q_s32(int32_t *p, int32x4_t a) { memcpy(p, &a, sizeof a); }
M void vst1q_s8(int8_t *p, int8x16_t a) { memcpy(p, &a, sizeof a); }
M void vst1q_u8(uint8_t *p, uint8x16_t a) { memcpy(p, &a, sizeof a); }
OP2(veorq_u8, uint8x16_t, 16, a.v[i] ^ b.v[i])
OP2(vzip1q_f32, float32x4_t, 4, i % 2 ? b.v[i / 2] : a.v[i / 2])
OP2(vzip2q_f32, float32x4_t, 4, i % 2 ? b.v[2 + i / 2] : a.v[2 + i / 2])
OP2(vshlq_s32, int32x4_t, 4, (int32_t)((uint32_t)a.v[i] << b.v[i])) /* (shifts to the left only) */
M int8x16_t vreinterpretq_s8_u8(uint8x16_t a) { int8x16_t r; memcpy(&r, &a, 16); return r; }
M int16x8_t vreinterpretq_s16_s32(int32x4_t a) { int16x8_t r; memcpy(&r, &a, 16); return r; }
#define vshrq_n_s32(a, k) shr_model(a, k)
M int32x4_t shr_model(int32x4_t a, int k) { EACH(4) a.v[i] >>= k; return a; }
#define vsliq_n_s32(a, b, k) sli_model(a, b, k)
M int32x4_t sli_model(int32x4_t a, int32x4_t b, int k) {
    EACH(4) a.v[i] = (int32_t)(((uint32_t)b.v[i] << k) | ((uint32_t)a.v[i] & ((1u << k) - 1)));
    return a;
}
M int32x4_t vmull_s16(int16x4_t a, int16x4_t b) { int32x4_t r; EACH(4) r.v[i] = (int32_t)a.v[i] * b.v[i]; return r; }
M int32x4_t vmull_high_s16(int16x8_t a, int16x8_t b) { int32x4_t r; EACH(4) r.v[i] = (int32_t)a.v[4 + i] * b.v[4 + i]; return r; }
M int32x4_t vpaddq_s32(int32x4_t a, int32x4_t b) {
    int32x4_t r = {{a.v[0] + a.v[1], a.v[2] + a.v[3], b.v[0] + b.v[1], b.v[2] + b.v[3]}};
    return r;
}
M int32_t held(int32_t x, int32_t lo, int32_t hi) { return x < lo ? lo : x > hi ? hi : x; }
M int16x4_t vqmovn_s32(int32x4_t a) { int16x4_t r; EACH(4) r.v[i] = (int16_t)held(a.v[i], -32768, 32767); return r; }
M int16x8_t vqmovn_high_s32(int16x4_t l, int32x4_t a) { return vcombine_s16(l, vqmovn_s32(a)); }
M int8x8_t vqmovn_s16(int16x8_t a) { int8x8_t r; EACH(8) r.v[i] = (int8_t)held(a.v[i], -128, 127); return r; }
M int8x16_t vqmovn_high_s16(int8x8_t l, int16x8_t a) {
    int8x16_t r;
    EACH(16) r.v[i] = i < 8 ? l.v[i] : (int8_t)held(a.v[i - 8], -128, 127);
    return r;
}
M uint16x4_t vqmovun_s32(int32x4_t a) { uint16x4_t r; EACH(4) r.v[i] = (uint16_t)held(a.v[i], 0, 65535); return r; }
M uint16x8_t vqmovun_high_s32(uint16x4_t l, int32x4_t a) {
    uint16x8_t r;
    EACH(8) r.v[i] = i < 4 ? l.v[i] : (uint16_t)held(a.v[i - 4], 0, 65535);
    return r;
}
M uint8x8_t vqmovn_u16(uint16x8_t a) { uint8x8_t r; EACH(8) r.v[i] = (uint8_t)held(a.v[i], 0, 255); return r; }
M uint8x16_t vqmovn_high_u16(uint8x8_t l, uint16x8_t a) { return vcombine_u8(l, vqmovn_u16(a)); }
M uint32x4_t vcgtq_f32(float32x4_t a, float32x4_t b) { uint32x4_t r; EACH(4) r.v[i] = a.v[i] > b.v[i] ? 0xffffffffu : 0; return r; }
M uint32_t vmaxvq_u32(uint32x4_t a) { uint32_t r = 0; EACH(4) r = a.v[i] > r ? a.v[i] : r; return r; }
#define vdotq_laneq_s32(a, b, c, k) dot_lane_model(a, b, c, k)
M int32x4_t dot_lane_model(int32x4_t a, int8x16_t b, int8x16_t c, int k) { EACH(16) a.v[i / 4] += b.v[i] * c.v[4 * k + i % 4]; return a; }

/* mat8_i8mm.c, neon_attention.c */
typedef struct { int64_t v[2]; } int64x2_t;
typedef struct { uint64_t v[2]; } uint64x2_t;
typedef struct { uint16_t v[8]; } bfloat16x8_t;
#define SAME(name, T, U) M T name(U a) { T r; memcpy(&r, &a, 16); return r; }
SAME(vreinterpretq_s64_s8, int64x2_t, int8x16_t)
SAME(vreinterpretq_s64_s32, int64x2_t, int32x4_t)
SAME(vreinterpretq_s32_s64, int32x4_t, int64x2_t)
SAME(vreinterpretq_s32_f32, int32x4_t, float32x4_t)
SAME(vreinterpretq_u64_u8, uint64x2_t, uint8x16_t)
SAME(vreinterpretq_u8_u64, uint8x16_t, uint64x2_t)
SAME(vreinterpretq_u16_bf16, uint16x8_t, bfloat16x8_t)
SAME(vreinterpretq_bf16_u16, bfloat16x8_t, uint16x8_t)
#undef SAME
M void vst1q_u16(uint16_t *p, uint16x8_t a) { memcpy(p, &a, sizeof a); }
LOAD(vld1_f32, float32x2_t, float)
M int64x2_t vdupq_n_s64(int64_t x) { int64x2_t r = {{x, x}}; return r; }
M int64x2_t vld1q_dup_s64(const int64_t *p) { int64x2_t r; memcpy(&r.v[0], p, 8); memcpy(&r.v[1], p, 8); return r; }
#define vst1q_lane_s64(p, a, i) memcpy(p, &(a).v[i], 8)
OP2(vshlq_s64, int64x2_t, 2, (int64_t)((uint64_t)a.v[i] << b.v[i])) /* (shifts to the left only) */
OP2(vzip1q_u64, uint64x2_t, 2, i ? b.v[0] : a.v[0])
OP2(vzip2q_u64, uint64x2_t, 2, i ? b.v[1] : a.v[1])
OP2(vuzp2q_s32, int32x4_t, 4, i < 2 ? a.v[2 * i + 1] : b.v[2 * i - 3])
OP2(vuzp1q_f32, float32x4_t, 4, i < 2 ? a.v[2 * i] : b.v[2 * i - 4])
OP2(vuzp2q_f32, float32x4_t, 4, i < 2 ? a.v[2 * i + 1] : b.v[2 * i - 3])
M float32x4_t vmulq_n_f32(float32x4_t a, float x) { EACH(4) a.v[i] *= x; return a; }
M float32x2_t vget_high_f32(float32x4_t a) { float32x2_t r = {{a.v[2], a.v[3]}}; return r; }
M float32x4_t vcombine_f32(float32x2_t a, float32x2_t b) { float32x4_t r = {{a.v[0], a.v[1], b.v[0], b.v[1]}}; return r; }
#define vextq_f32(a, b, k) ext_model(a, b, k)
M float32x4_t ext_model(float32x4_t a, float32x4_t b, int k) {
    float32x4_t r;
    EACH(4) r.v[i] = i + k < 4 ? a.v[i + k] : b.v[i + k - 4];
    return r;
}
/* two rows of 8 inputs by two of 8 weights: a 2 × 2 corner of the sums */
M int32x4_t vusmmlaq_s32(int32x4_t s, uint8x16_t a, int8x16_t b) {
    EACH(32) s.v[i / 8] += a.v[i / 16 * 8 + i % 8] * b.v[i / 8 % 2 * 8 + i % 8];
    return s;
}
M uint16_t bf16_model(float x) { /* (to the nearest, ties to even; NaN is not needed) */
    uint32_t u;
    memcpy(&u, &x, 4);
    return (uint16_t)((u + 0x7fff + (u >> 16 & 1)) >> 16);
}
M bfloat16x8_t vcvtq_low_bf16_f32(float32x4_t a) { bfloat16x8_t r = {{0}}; EACH(4) r.v[i] = bf16_model(a.v[i]); return r; }
M bfloat16x8_t vcvtq_high_bf16_f32(bfloat16x8_t l, float32x4_t a) { EACH(4) l.v[4 + i] = bf16_model(a.v[i]); return l; }
M float32x4_t vbfmmlaq_f32(float32x4_t s, bfloat16x8_t a, bfloat16x8_t b) {
    EACH(16) {
        const uint32_t x = (uint32_t)a.v[i / 8 * 4 + i % 4] << 16, y = (uint32_t)b.v[i / 4 % 2 * 4 + i % 4] << 16;
        float f, g;
        memcpy(&f, &x, 4);
        memcpy(&g, &y, 4);
        s.v[i / 4] += f * g;
    }
    return s;
}

/* ivf_neon.c, vector.c */
LOAD(vld1_u8, uint8x8_t, uint8_t)
LOAD(vld1q_u32, uint32x4_t, uint32_t)
OP2(vaddq_s8, int8x16_t, 16, (int8_t)(a.v[i] + b.v[i]))
OP2(vaddq_u8, uint8x16_t, 16, (uint8_t)(a.v[i] + b.v[i]))
OP2(vsubq_u8, uint8x16_t, 16, (uint8_t)(a.v[i] - b.v[i]))
OP2(vmulq_u8, uint8x16_t, 16, (uint8_t)(a.v[i] * b.v[i]))
OP2(vmulq_u16, uint16x8_t, 8, (uint16_t)(a.v[i] * b.v[i]))
OP2(vmulq_u32, uint32x4_t, 4, a.v[i] * b.v[i])
OP2(vcleq_u8, uint8x16_t, 16, a.v[i] <= b.v[i] ? 0xFF : 0)
OP2(vdivq_f64, float64x2_t, 2, a.v[i] / b.v[i])
OP2(vmaxq_f64, float64x2_t, 2, fmax(a.v[i], b.v[i]))
OP2(vminq_f64, float64x2_t, 2, fmin(a.v[i], b.v[i]))
M float64x2_t vrndq_f64(float64x2_t a) { EACH(2) a.v[i] = trunc(a.v[i]); return a; }
M uint8x16_t vcleq_s8(int8x16_t a, int8x16_t b) { uint8x16_t r; EACH(16) r.v[i] = a.v[i] <= b.v[i] ? 0xFF : 0; return r; }
M uint32x4_t vcleq_f32(float32x4_t a, float32x4_t b) { uint32x4_t r; EACH(4) r.v[i] = a.v[i] <= b.v[i] ? 0xffffffffu : 0; return r; }
M uint8x16_t vcntq_u8(uint8x16_t a) { EACH(16) a.v[i] = (uint8_t)__builtin_popcount(a.v[i]); return a; }
M int8x16_t vdupq_n_s8(int8_t x) { int8x16_t r; EACH(16) r.v[i] = x; return r; }
M uint16x8_t vdupq_n_u16(uint16_t x) { uint16x8_t r; EACH(8) r.v[i] = x; return r; }
M uint8x8_t vcreate_u8(uint64_t x) { uint8x8_t r; memcpy(&r, &x, 8); return r; }
M uint8x16_t vreinterpretq_u8_s8(int8x16_t a) { uint8x16_t r; memcpy(&r, &a, 16); return r; }
M uint16x4_t vget_low_u16(uint16x8_t a) { uint16x4_t r; EACH(4) r.v[i] = a.v[i]; return r; }
M uint16x8_t vcombine_u16(uint16x4_t a, uint16x4_t b) { uint16x8_t r; EACH(8) r.v[i] = i < 4 ? a.v[i] : b.v[i - 4]; return r; }
M uint16x4_t vmovn_u32(uint32x4_t a) { uint16x4_t r; EACH(4) r.v[i] = (uint16_t)a.v[i]; return r; }
M uint32x4_t vmovl_u16(uint16x4_t a) { uint32x4_t r; EACH(4) r.v[i] = a.v[i]; return r; }
M uint32x4_t vmovl_high_u16(uint16x8_t a) { uint32x4_t r; EACH(4) r.v[i] = a.v[4 + i]; return r; }
M uint16x8_t vaddw_u8(uint16x8_t a, uint8x8_t b) { EACH(8) a.v[i] = (uint16_t)(a.v[i] + b.v[i]); return a; }
M uint16x8_t vaddw_high_u8(uint16x8_t a, uint8x16_t b) { EACH(8) a.v[i] = (uint16_t)(a.v[i] + b.v[8 + i]); return a; }
M uint16x8_t vpaddlq_u8(uint8x16_t a) { uint16x8_t r; EACH(8) r.v[i] = (uint16_t)(a.v[2 * i] + a.v[2 * i + 1]); return r; }
M uint32x4_t vpaddlq_u16(uint16x8_t a) { uint32x4_t r; EACH(4) r.v[i] = (uint32_t)a.v[2 * i] + a.v[2 * i + 1]; return r; }
M uint64x2_t vpaddlq_u32(uint32x4_t a) { uint64x2_t r; EACH(2) r.v[i] = (uint64_t)a.v[2 * i] + a.v[2 * i + 1]; return r; }
M uint16x8_t vpadalq_u8(uint16x8_t s, uint8x16_t a) { EACH(8) s.v[i] = (uint16_t)(s.v[i] + a.v[2 * i] + a.v[2 * i + 1]); return s; }
M uint32_t vaddlvq_u16(uint16x8_t a) { uint32_t r = 0; EACH(8) r += a.v[i]; return r; }
M int32_t vaddvq_s32(int32x4_t a) { return a.v[0] + a.v[1] + a.v[2] + a.v[3]; }
M float32x4_t vcvtq_f32_u32(uint32x4_t a) { float32x4_t r; EACH(4) r.v[i] = (float)a.v[i]; return r; }
M int32x4_t vcvtq_s32_f32(float32x4_t a) { int32x4_t r; EACH(4) r.v[i] = (int32_t)a.v[i]; return r; } /* (numbers that fit) */
#define vgetq_lane_u64(a, k) ((a).v[k])
#define vgetq_lane_f64(a, k) ((a).v[k])
#define vshrq_n_u8(a, k) shr8_model(a, k)
M uint8x16_t shr8_model(uint8x16_t a, int k) { EACH(16) a.v[i] = (uint8_t)(a.v[i] >> k); return a; }
#define vdupq_laneq_f32(a, k) vdupq_n_f32((a).v[k])
#define vfmaq_laneq_f32(a, b, c, k) vfmaq_f32(a, b, vdupq_n_f32((c).v[k]))

#undef M
#undef EACH
#undef LOAD
#undef OP2
#endif
