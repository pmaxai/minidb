/* 8-bit products with NEON's dot product instructions (ARMv8.2): see
 * mat8.h, mat8_int.h. */
#include "mat8_int.h"
#include "neon.h"

#if defined(HAVE_NEON) && defined(NEON_SDOT)
#include <math.h>
#include <stdlib.h>
#include <string.h>

#ifdef NEON_MODEL
#include "../unittests/neon_model.h"
#else
#include <arm_neon.h>
#endif

/* 2^y for y ≤ 0 (amx_attention.c's cubic). */
static inline float32x4_t exp2_neg(float32x4_t y) {
    y = vmaxq_f32(y, vdupq_n_f32(-126.0f));
    const float32x4_t whole = vrndmq_f32(y), f = vsubq_f32(y, whole);
    float32x4_t p = vfmaq_f32(vdupq_n_f32(0.22606727f), vdupq_n_f32(0.07802449f), f);
    p = vfmaq_f32(vdupq_n_f32(0.69583344f), p, f);
    p = vfmaq_f32(vdupq_n_f32(0.99992526f), p, f);
    return vmulq_f32(p, vreinterpretq_f32_s32(vshlq_n_s32(vaddq_s32(vcvtnq_s32_f32(whole), vdupq_n_s32(127)), 23)));
}

static inline void turn4(const float *x, size_t step, float *to, size_t tostep) {
    const float32x4_t r0 = vld1q_f32(x), r1 = vld1q_f32(x + step), r2 = vld1q_f32(x + 2 * step), r3 = vld1q_f32(x + 3 * step);
    const float32x4_t a = vzip1q_f32(r0, r2), b = vzip2q_f32(r0, r2), c = vzip1q_f32(r1, r3), d = vzip2q_f32(r1, r3);
    vst1q_f32(to, vzip1q_f32(a, c));
    vst1q_f32(to + tostep, vzip2q_f32(a, c));
    vst1q_f32(to + 2 * tostep, vzip1q_f32(b, d));
    vst1q_f32(to + 3 * tostep, vzip2q_f32(b, d));
}

static inline void to_bytes(const float *x, float32x4_t inv, int8_t *to) {
    int32x4_t v[4];
    for (int k = 0; k < 4; k++) v[k] = vcvtnq_s32_f32(vmulq_f32(vld1q_f32(x + 4 * k), inv));
    const int16x8_t a = vqmovn_high_s32(vqmovn_s32(v[0]), v[1]), b = vqmovn_high_s32(vqmovn_s32(v[2]), v[3]);
    vst1q_s8(to, vqmovn_high_s16(vqmovn_s16(a), b));
}

static inline void to_gelu(const int32_t *g, uint8_t *to) {
    const uint16x8_t a = vqmovun_high_s32(vqmovun_s32(vld1q_s32(g)), vld1q_s32(g + 4));
    const uint16x8_t b = vqmovun_high_s32(vqmovun_s32(vld1q_s32(g + 8)), vld1q_s32(g + 12));
    vst1q_u8(to, vqmovn_high_u16(vqmovn_u16(a), b));
}

static float scale_of(const float *w, size_t n, float large) { return (void)w, (void)n, large / 127; }

/* The sums of 1 … 4 rows with 16 outputs (four registers): mat8_kern.h's
 * sums_of. 16 inputs of a row at a time, whose fours are lanes. */
enum { SUM_ROWS = 4 };
#define ROWS(DO) DO(0) DO(1) DO(2) DO(3)
#define SUM_START(r) int32x4_t a##r = s0, b##r = s1, c##r = s2, d##r = s3;
#define SUM_INPUT(r) const int8x16_t x##r = R > r ? vreinterpretq_s8_u8(veorq_u8(vld1q_u8(x + r * row), flip)) : vreinterpretq_s8_u8(flip);
#define SUM_LANE(r, k) \
    if (R > r) { \
        a##r = vdotq_laneq_s32(a##r, w0, x##r, k); \
        b##r = vdotq_laneq_s32(b##r, w1, x##r, k); \
        c##r = vdotq_laneq_s32(c##r, w2, x##r, k); \
        d##r = vdotq_laneq_s32(d##r, w3, x##r, k); \
    }
#define SUM_FOUR(k) { \
        const int8x16_t w0 = vld1q_s8(w + 64 * k), w1 = vld1q_s8(w + 64 * k + 16); \
        const int8x16_t w2 = vld1q_s8(w + 64 * k + 32), w3 = vld1q_s8(w + 64 * k + 48); \
        SUM_LANE(0, k) SUM_LANE(1, k) SUM_LANE(2, k) SUM_LANE(3, k) \
    }
#define SUM_END(r) \
    if (R > r) { \
        vst1q_s32(s + 16 * r, a##r); \
        vst1q_s32(s + 16 * r + 4, b##r); \
        vst1q_s32(s + 16 * r + 8, c##r); \
        vst1q_s32(s + 16 * r + 12, d##r); \
    }
NEON_SDOT_FN static inline __attribute__((always_inline)) void sums(const uint8_t *x, size_t row, const int8_t *w, int quads, const int32_t *start,
                                                                    int32_t *s, const int R) {
    const uint8x16_t flip = vdupq_n_u8(0x80);
    const int32x4_t s0 = vld1q_s32(start), s1 = vld1q_s32(start + 4), s2 = vld1q_s32(start + 8), s3 = vld1q_s32(start + 12);
    ROWS(SUM_START)
    for (; quads > 0; quads -= 4, x += 16, w += 256) {
        ROWS(SUM_INPUT)
        SUM_FOUR(0) SUM_FOUR(1) SUM_FOUR(2) SUM_FOUR(3)
    }
    ROWS(SUM_END)
}

NEON_SDOT_FN static void sums_of(const uint8_t *x, size_t row, const int8_t *w, int quads, const int32_t *start, int32_t *s, int R) {
    switch (R) {
    case 1: sums(x, row, w, quads, start, s, 1); break;
    case 2: sums(x, row, w, quads, start, s, 2); break;
    case 3: sums(x, row, w, quads, start, s, 3); break;
    default: sums(x, row, w, quads, start, s, 4); break;
    }
}

#define LESS 128
#define VEC_FN
#define VW 4
#define VROWS 12
#define VF float32x4_t
#define V_LOAD vld1q_f32
#define V_STORE vst1q_f32
#define V_LOADU vld1q_f32
#define V_STOREU vst1q_f32
#define V_SET1 vdupq_n_f32
#define V_FMA(a, b, c) vfmaq_f32(c, a, b)
#define V_SUB vsubq_f32
#define V_MUL vmulq_f32
#define V_ADD vaddq_f32
#define V_MAX vmaxq_f32
#define V_MIN vminq_f32
#define V_DIV vdivq_f32
#define V_ABS vabsq_f32
#define V_ABOVE(a, b) (vmaxvq_u32(vcgtq_f32(a, b)) != 0)
#define V_EXP2 exp2_neg
#define V_TURN turn4
#define V_CVT vcvtq_f32_s32
#define VI int32x4_t
#define VI_LOAD vld1q_s32
#define VI_STORE vst1q_s32
#define VI_SET1 vdupq_n_s32
#define VI_PAIR(a, b) vsliq_n_s32(a, b, 16)
#define VI_BYTE(v, j) vshrq_n_s32(vshlq_s32(v, vdupq_n_s32(24 - 8 * (j))), 24)
#define VI_ROUND vcvtnq_s32_f32
static inline int32x4_t VI_MADD(int32x4_t s, int32x4_t a, int32x4_t b) {
    const int16x8_t x = vreinterpretq_s16_s32(a), y = vreinterpretq_s16_s32(b);
    return vaddq_s32(s, vpaddq_s32(vmull_s16(vget_low_s16(x), vget_low_s16(y)), vmull_high_s16(x, y)));
}
#include "att_kern.h"
#include "mat8_kern.h"

const Mat8Ops *mat8_neon(void) {
    static const Mat8Ops ops = {false, pack, act_rows, product, att_run, att_room, att_keys};
    return neon_has_sdot() ? &ops : NULL;
}
#else
const Mat8Ops *mat8_neon(void) { return NULL; }
#endif
