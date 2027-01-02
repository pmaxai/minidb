/* 8-bit products with NEON's dot product instructions (ARMv8.2): see
 * mat8.h, mat8_int.h. mat8_i8mm.c includes this file with I8MM defined:
 * the same with the matrix product instructions (ARMv8.6, optional from
 * 8.2 on), twice as many products each. */
#include "mat8_int.h"
#include "neon.h"

#ifdef I8MM
#include "neon_attention.h"
#define NEON_KERNELS mat8_i8mm
#define KERNELS_ARG bool halves
#define NO_KERNELS ((void)halves, NULL)
#else
#define NEON_KERNELS mat8_neon
#define KERNELS_ARG void
#define NO_KERNELS NULL
#endif

#if defined(HAVE_NEON) && (defined(I8MM) ? defined(NEON_I8MM) : defined(NEON_SDOT))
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

#ifdef I8MM
/* ---- the sums by 2 × 8 × 2 products ----
 *
 * The weights lie with 8 inputs of an output next to each other, those of
 * two outputs in a register (16 outputs: 8 registers per 8 inputs); two
 * rows' 8 inputs make another (rows_in_pairs), and the product of both is a
 * 2 × 2 corner of the sums. Six rows are as many as there are registers
 * for: 24 with sums, 3 with inputs, one for the weights. */
#define OWN_LAYOUT
static inline void lay_out(const int8_t *rows, size_t wide, int8_t *to) {
    for (size_t q = 0; q < wide; q += 8, to += 128) {
        for (size_t j = 0; j < 16; j++) memcpy(to + 8 * j, rows + j * wide + q, 8);
    }
}

/* Rows 2r and 2r + 1 from their own bytes to pairs: of each 16 inputs, line
 * 2r gets the first 8 of both, line 2r + 1 the others. */
static void rows_in_pairs(Act8 *a) {
    if (a->T % 2) memset(act8_line(a, a->T, 0), 0, a->row);
    for (int t = 0; t < a->T; t += 2) {
        uint8_t *x = act8_line(a, t, 0), *y = x + a->row;
        for (size_t i = 0; i < a->row; i += 16) {
            const uint64x2_t u = vreinterpretq_u64_u8(vld1q_u8(x + i)), v = vreinterpretq_u64_u8(vld1q_u8(y + i));
            vst1q_u8(x + i, vreinterpretq_u8_u64(vzip1q_u64(u, v)));
            vst1q_u8(y + i, vreinterpretq_u8_u64(vzip2q_u64(u, v)));
        }
    }
}

/* The weights of input j for the 16 outputs whose tiles start at w. */
static inline void weights_of(const int8_t *w, int j, int32x4_t out[4]) {
    const size_t u = (size_t)j;
    const int8_t *line = w + u / 64 * TILE + u % 64 / 8 * 128;
    const int64x2_t up = vdupq_n_s64(56 - 8 * (int64_t)(u % 8)); /* (the byte to the top of its 8) */
    for (int c = 0; c < 4; c++) {
        const int64x2_t a = vshlq_s64(vreinterpretq_s64_s8(vld1q_s8(line + 32 * c)), up);
        const int64x2_t b = vshlq_s64(vreinterpretq_s64_s8(vld1q_s8(line + 32 * c + 16)), up);
        out[c] = vshrq_n_s32(vuzp2q_s32(vreinterpretq_s32_s64(a), vreinterpretq_s32_s64(b)), 24);
    }
}

enum { SUM_ROWS = 6 };
#define PAIRS(DO) DO(0) DO(1) DO(2)
#define OUTS(DO, r) DO(r, 0) DO(r, 1) DO(r, 2) DO(r, 3) DO(r, 4) DO(r, 5) DO(r, 6) DO(r, 7)
#define SUM_START1(r, k) int32x4_t s##r##k = vreinterpretq_s32_s64(vld1q_dup_s64((const int64_t *)(const void *)(start + 2 * k)));
#define SUM_START(r) OUTS(SUM_START1, r)
/* (the order of the instructions as written: gcc would load the weights
 * ahead, more of them than there are registers left) */
#define IN_ORDER __asm__ volatile("" ::: "memory");
#define SUM_INPUT(r) const uint8x16_t x##r = R > 2 * r ? vld1q_u8(from + 2 * r * row) : vdupq_n_u8(0);
#define SUM_PAIR(r, k) if (R > 2 * r) s##r##k = vusmmlaq_s32(s##r##k, x##r, wk);
#define SUM_OUT(at, k) { \
        const int8x16_t wk = vld1q_s8(at + 16 * k); \
        SUM_PAIR(0, k) SUM_PAIR(1, k) SUM_PAIR(2, k) \
        IN_ORDER \
    }
#define SUM_END1(r, k) { \
        const int64x2_t v = vreinterpretq_s64_s32(s##r##k); \
        vst1q_lane_s64((int64_t *)(void *)(s + 32 * r + 2 * k), v, 0); \
        if (R > 2 * r + 1) vst1q_lane_s64((int64_t *)(void *)(s + 32 * r + 16 + 2 * k), v, 1); \
    }
#define SUM_END(r) if (R > 2 * r) { OUTS(SUM_END1, r) }
NEON_I8MM_FN static inline __attribute__((always_inline)) void sums(const uint8_t *x, size_t row, const int8_t *w, int quads, const int32_t *start,
                                                                    int32_t *s, const int R) {
    const size_t block = (size_t)quads * 64; /* (the next outputs' weights: asked for while these are multiplied) */
    const uint8_t *from = x;
    ptrdiff_t step = (ptrdiff_t)row; /* (to the line with the other 8 inputs of 16, and back: step and 16 − step in turn) */
    PAIRS(SUM_START)
    for (int k = quads / 2; k > 0; k--, w += 128) { /* 8 inputs (one body: unrolled, gcc moves sums about) */
        __builtin_prefetch(w + block);
        __builtin_prefetch(w + block + 64);
        PAIRS(SUM_INPUT)
        OUTS(SUM_OUT, w)
        from += step;
        step = 16 - step;
    }
    PAIRS(SUM_END)
}

NEON_I8MM_FN static void sums_of(const uint8_t *x, size_t row, const int8_t *w, int quads, const int32_t *start, int32_t *s, int R) {
    switch (R) {
    case 1: sums(x, row, w, quads, start, s, 1); break;
    case 2: sums(x, row, w, quads, start, s, 2); break;
    case 3: sums(x, row, w, quads, start, s, 3); break;
    case 4: sums(x, row, w, quads, start, s, 4); break;
    case 5: sums(x, row, w, quads, start, s, 5); break;
    default: sums(x, row, w, quads, start, s, 6); break;
    }
}
#define LESS 0
#else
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
#endif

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

const Mat8Ops *NEON_KERNELS(KERNELS_ARG) {
#ifdef I8MM
    static const Mat8Ops ops = {false, pack, act_rows, product, att_run, att_room, att_keys, rows_in_pairs};
    static const Mat8Ops bf16 = {false, pack, act_rows, product, neon_attention, neon_keys_room, neon_keys, rows_in_pairs};
    return !neon_has_i8mm() ? NULL : halves && neon_has_bf16() ? &bf16 : &ops;
#else
    static const Mat8Ops ops = {false, pack, act_rows, product, att_run, att_room, att_keys, NULL};
    return neon_has_sdot() ? &ops : NULL;
#endif
}
#else
const Mat8Ops *NEON_KERNELS(KERNELS_ARG) { return NO_KERNELS; }
#endif
