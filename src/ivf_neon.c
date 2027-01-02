#include "ivf_neon.h"

#ifdef HAVE_NEON

#include <math.h>
#include <string.h>

#ifdef NEON_MODEL
#include "../unittests/neon_model.h"
#else
#include <arm_neon.h>
#endif

/* ---- 8-bit products ---- */

#ifndef NEON_SDOT
void neon_bytes_dots(const uint8_t *q, const int8_t *c, uint32_t pad, const int32_t *sum, int n, int32_t *out) {
    (void)q, (void)c, (void)pad, (void)sum, (void)n, (void)out; /* (neon_has_sdot says no) */
}
void neon_bytes_dots_at(const uint8_t *q, const int8_t *c, uint32_t pad, const int32_t *sum, const uint32_t *rows, int n, int32_t *out) {
    (void)q, (void)c, (void)pad, (void)sum, (void)rows, (void)n, (void)out;
}
#else
/* Σ (q − 128)·c of four rows. (A sum waits for itself only: its next
 * product is added in the cycle after.) */
NEON_SDOT_FN static inline __attribute__((always_inline)) void dots4(const uint8_t *q, const int8_t *const c[4], uint32_t pad, int32_t *out) {
    const uint8x16_t flip = vdupq_n_u8(0x80);
    int32x4_t s0 = vdupq_n_s32(0), s1 = s0, s2 = s0, s3 = s0;
    for (uint32_t i = 0; i < pad; i += 16) {
        const int8x16_t x = vreinterpretq_s8_u8(veorq_u8(vld1q_u8(q + i), flip));
        s0 = vdotq_s32(s0, x, vld1q_s8(c[0] + i));
        s1 = vdotq_s32(s1, x, vld1q_s8(c[1] + i));
        s2 = vdotq_s32(s2, x, vld1q_s8(c[2] + i));
        s3 = vdotq_s32(s3, x, vld1q_s8(c[3] + i));
    }
    vst1q_s32(out, vpaddq_s32(vpaddq_s32(s0, s1), vpaddq_s32(s2, s3)));
}

NEON_SDOT_FN static inline int32_t dots1(const uint8_t *q, const int8_t *c, uint32_t pad) {
    const uint8x16_t flip = vdupq_n_u8(0x80);
    int32x4_t s = vdupq_n_s32(0);
    for (uint32_t i = 0; i < pad; i += 16) s = vdotq_s32(s, vreinterpretq_s8_u8(veorq_u8(vld1q_u8(q + i), flip)), vld1q_s8(c + i));
    return vaddvq_s32(s);
}

NEON_SDOT_FN void neon_bytes_dots(const uint8_t *q, const int8_t *c, uint32_t pad, const int32_t *sum, int n, int32_t *out) {
    int r = 0;
    for (; r + 4 <= n; r += 4, c += 4 * (size_t)pad) {
        dots4(q, (const int8_t *const[4]){c, c + pad, c + 2 * (size_t)pad, c + 3 * (size_t)pad}, pad, out + r);
    }
    for (; r < n; r++, c += pad) out[r] = dots1(q, c, pad);
    for (r = 0; r < n; r++) out[r] += 128 * sum[r];
}

NEON_SDOT_FN void neon_bytes_dots_at(const uint8_t *q, const int8_t *c, uint32_t pad, const int32_t *sum, const uint32_t *rows, int n, int32_t *out) {
    int r = 0;
    for (; r + 4 <= n; r += 4) {
        const int8_t *at[4];
        for (int k = 0; k < 4; k++) at[k] = c + (size_t)rows[r + k] * pad;
        for (int k = r + 4; k < r + 8 && k < n; k++) { /* (rows all over memory: the next four are asked for) */
            for (uint32_t i = 0; i < pad; i += 64) __builtin_prefetch(c + (size_t)rows[k] * pad + i);
        }
        dots4(q, at, pad, out + r);
    }
    for (; r < n; r++) out[r] = dots1(q, c + (size_t)rows[r] * pad, pad);
    for (r = 0; r < n; r++) out[r] += 128 * sum[rows[r]];
}
#endif

/* ---- the query of the short codes ---- */

/* A group's 16 entries at once, as tables_avx2. */
void neon_bit_tables(const float *q, uint32_t groups, uint8_t *tab, float *range, double *least, double *all, float *lost) {
    const float32x4_t none = vdupq_n_f32(0);
    float32x4_t widest = none;
    float64x2_t negs = vdupq_n_f64(0), sum = negs;
    for (uint32_t g = 0; g < groups; g += 2) {
        const float32x4_t x = vld1q_f32(q + 4 * (size_t)g), y = vld1q_f32(q + 4 * (size_t)g + 4);
        widest = vmaxq_f32(widest, vpaddq_f32(vpaddq_f32(vabsq_f32(x), vabsq_f32(y)), none));
        const float32x4_t nx = vminq_f32(x, none), ny = vminq_f32(y, none);
        negs = vaddq_f64(negs, vaddq_f64(vaddq_f64(vcvt_f64_f32(vget_low_f32(nx)), vcvt_high_f64_f32(nx)),
                                         vaddq_f64(vcvt_f64_f32(vget_low_f32(ny)), vcvt_high_f64_f32(ny))));
        sum = vaddq_f64(sum, vaddq_f64(vaddq_f64(vcvt_f64_f32(vget_low_f32(x)), vcvt_high_f64_f32(x)),
                                       vaddq_f64(vcvt_f64_f32(vget_low_f32(y)), vcvt_high_f64_f32(y))));
    }
    *range = vmaxvq_f32(widest), *least = vaddvq_f64(negs), *all = vaddvq_f64(sum);
    const float inv = *range > 0 ? 127 / *range : 0;
    static const float b0[4] = {0, 1, 0, 1}, b1[4] = {0, 0, 1, 1};
    const float32x4_t bit0 = vld1q_f32(b0), bit1 = vld1q_f32(b1), half = vdupq_n_f32(0.5f);
    const uint8x16_t most = vdupq_n_u8(127);
    float32x4_t moved = none;
    for (uint32_t g = 0; g < groups; g++) {
        const float32x4_t x = vmulq_n_f32(vld1q_f32(q + 4 * (size_t)g), inv);
        const float zero = -vaddvq_f32(vminq_f32(x, none));
        float32x4_t e[4];
        e[0] = vfmaq_laneq_f32(vfmaq_laneq_f32(vdupq_n_f32(zero), bit0, x, 0), bit1, x, 1);
        e[1] = vaddq_f32(e[0], vdupq_laneq_f32(x, 2));
        e[2] = vaddq_f32(e[0], vdupq_laneq_f32(x, 3));
        e[3] = vaddq_f32(e[1], vdupq_laneq_f32(x, 3));
        int32x4_t u[4];
        for (int k = 0; k < 4; k++) u[k] = vcvtq_s32_f32(vaddq_f32(e[k], half)); /* (at most 127 and a rounding) */
        for (int k = 0; k < 4; k++) {
            const float32x4_t d = vsubq_f32(vcvtq_f32_s32(u[k]), e[k]);
            moved = vfmaq_f32(moved, d, d);
        }
        const uint16x8_t lo = vqmovun_high_s32(vqmovun_s32(u[0]), u[1]), hi = vqmovun_high_s32(vqmovun_s32(u[2]), u[3]);
        vst1q_u8(tab + 16 * (size_t)g, vminq_u8(vqmovn_high_u16(vqmovn_u16(lo), hi), most));
    }
    *lost = vaddvq_f32(moved);
}

/* In doubles, as planes_plain: the step is given, so are the levels but
 * where a number falls on a boundary to the last digit. */
double neon_planes(const float *q, uint32_t dims, int nb, double half, double step, size_t pad, uint64_t *plane, double *sum) {
    const float64x2_t st = vdupq_n_f64(step), vhalf = vdupq_n_f64(half), most = vdupq_n_f64(2 * half), none = vdupq_n_f64(0);
    float64x2_t lost2 = none, total2 = none;
    double lost = 0, total = 0;
    for (uint32_t w0 = 0; w0 < dims; w0 += 64) {
        const uint32_t n = dims - w0 < 64 ? dims - w0 : 64;
        _Alignas(16) uint8_t u8[64] = {0};
        uint32_t k = 0;
        for (; k + 4 <= n; k += 4) {
            const float32x4_t v = vld1q_f32(q + w0 + k);
            const float64x2_t qd[2] = {vcvt_f64_f32(vget_low_f32(v)), vcvt_high_f64_f32(v)};
            for (int j = 0; j < 2; j++) {
                const float64x2_t x = vaddq_f64(vaddq_f64(vdivq_f64(qd[j], st), vhalf), vdupq_n_f64(0.5));
                const float64x2_t u = vrndq_f64(vminq_f64(vmaxq_f64(x, none), most));
                const float64x2_t back = vmulq_f64(vsubq_f64(u, vhalf), st), d = vsubq_f64(back, qd[j]);
                lost2 = vfmaq_f64(lost2, d, d);
                total2 = vaddq_f64(total2, back);
                u8[k + 2 * (uint32_t)j] = (uint8_t)vgetq_lane_f64(u, 0), u8[k + 2 * (uint32_t)j + 1] = (uint8_t)vgetq_lane_f64(u, 1);
            }
        }
        for (; k < n; k++) {
            const double qi = q[w0 + k], x = qi / step + half + 0.5;
            const int u = x < 0 ? 0 : x >= 2 * half + 1 ? (int)(2 * half) : (int)x;
            const double back = (u - half) * step;
            lost += (back - qi) * (back - qi);
            total += back;
            u8[k] = (uint8_t)u;
        }
        /* bit p of 8 bytes gathered by one multiply (planes_plain) */
        for (int p = 0; p < nb; p++) {
            uint64_t word = 0;
            for (int j = 0; j < 8; j++) {
                uint64_t x;
                memcpy(&x, u8 + 8 * j, 8);
                word |= (((x >> p) & 0x0101010101010101ULL) * 0x0102040810204080ULL >> 56) << (8 * j);
            }
            plane[(size_t)p * pad + w0 / 64] |= word;
        }
    }
    *sum = total + vaddvq_f64(total2);
    return lost + vaddvq_f64(lost2);
}

/* ---- the scans ---- */

/* Rows are kept one by one: a few of a hundred are. Bit i of the result is
 * set for the rows at + i of 16 whose least distance is within lim. */
static inline uint32_t bits16(uint32x4_t a, uint32x4_t b, uint32x4_t c, uint32x4_t d) {
    static const uint8_t bit[16] = {1, 2, 4, 8, 16, 32, 64, 128, 1, 2, 4, 8, 16, 32, 64, 128};
    const uint8x16_t m = vcombine_u8(vmovn_u16(vcombine_u16(vmovn_u32(a), vmovn_u32(b))), vmovn_u16(vcombine_u16(vmovn_u32(c), vmovn_u32(d))));
    const uint8x16_t t = vandq_u8(m, vld1q_u8(bit));
    return (uint32_t)vaddv_u8(vget_low_u8(t)) | (uint32_t)vaddv_u8(vget_high_u8(t)) << 8;
}

typedef struct Found {
    uint32_t *out;
    float *est, *low;
    uint32_t n;
} Found;

/* The numbers a, b and err of 16 rows from `at` on lie at na, nb, ne; sq:
 * what each row's code says of s·q. */
static inline __attribute__((always_inline)) void put16(Found *f, const float *na, const float *nb, const float *ne, const float32x4_t sq[4],
                                                        float base, float slack, float lim, uint32_t at, uint32_t rows) {
    const float32x4_t vbase = vdupq_n_f32(base), vslack = vdupq_n_f32(slack), vlim = vdupq_n_f32(lim);
    float32x4_t d[4], l[4];
    for (int k = 0; k < 4; k++) {
        d[k] = vfmsq_f32(vaddq_f32(vbase, vld1q_f32(nb + 4 * k)), vld1q_f32(na + 4 * k), sq[k]);
        l[k] = vfmsq_f32(d[k], vslack, vld1q_f32(ne + 4 * k));
    }
    uint32_t m = bits16(vcleq_f32(l[0], vlim), vcleq_f32(l[1], vlim), vcleq_f32(l[2], vlim), vcleq_f32(l[3], vlim));
    if (rows < 16) m &= (1u << rows) - 1;
    if (!m) return;
    float ds[16], ls[16];
    for (int k = 0; k < 4; k++) vst1q_f32(ds + 4 * k, d[k]), vst1q_f32(ls + 4 * k, l[k]);
    for (; m; m &= m - 1) {
        const uint32_t i = (uint32_t)__builtin_ctz(m), o = f->n++;
        f->out[o] = at + i, f->est[o] = ds[i], f->low[o] = ls[i];
    }
}

/* 16 rows an instruction: scan_cols_avx2. */
uint32_t neon_scan_cols(const BitQuery *b, const uint8_t *cols, uint32_t n, float base, float slack, float lim, uint32_t *out,
                        float *est, float *low) {
    const size_t block = bits_cols_block(b->dims), lines = block / BITS_BLOCK - 3 * sizeof(float);
    const uint8x16_t nib = vdupq_n_u8(0x0F);
    const float32x4_t step = vdupq_n_f32(b->tstep), zero = vdupq_n_f32(b->tzero);
    Found f = {out, est, low, 0};
    for (uint32_t at = 0; at < n; at += BITS_BLOCK, cols += block) {
        uint16x8_t lo[4], hi[4];
        for (int k = 0; k < 4; k++) lo[k] = hi[k] = vdupq_n_u16(0);
        for (size_t p = 0; p < lines; p++) {
            const uint8_t *x = cols + p * BITS_BLOCK;
            const uint8x16_t t0 = vld1q_u8(b->tab + 32 * p), t1 = vld1q_u8(b->tab + 32 * p + 16);
            __builtin_prefetch(x + block); /* (the next block's line) */
#define ROWS16(k) { \
                const uint8x16_t v = vld1q_u8(x + 16 * k); \
                const uint8x16_t s = vaddq_u8(vqtbl1q_u8(t0, vandq_u8(v, nib)), vqtbl1q_u8(t1, vshrq_n_u8(v, 4))); \
                lo[k] = vaddw_u8(lo[k], vget_low_u8(s)); \
                hi[k] = vaddw_high_u8(hi[k], s); \
            }
            ROWS16(0) ROWS16(1) ROWS16(2) ROWS16(3)
#undef ROWS16
        }
        const float *num = (const float *)(const void *)(cols + lines * BITS_BLOCK);
        const uint32_t rows = n - at < BITS_BLOCK ? n - at : BITS_BLOCK;
        for (uint32_t r = 0; r < rows; r += 16) {
            const uint16x8_t u0 = lo[r / 16], u1 = hi[r / 16];
            const float32x4_t sq[4] = {
                vfmaq_f32(zero, vcvtq_f32_u32(vmovl_u16(vget_low_u16(u0))), step), vfmaq_f32(zero, vcvtq_f32_u32(vmovl_high_u16(u0)), step),
                vfmaq_f32(zero, vcvtq_f32_u32(vmovl_u16(vget_low_u16(u1))), step), vfmaq_f32(zero, vcvtq_f32_u32(vmovl_high_u16(u1)), step)};
            put16(&f, num + r, num + BITS_BLOCK + r, num + 2 * BITS_BLOCK + r, sq, base, slack, lim, at + r, rows - r);
        }
    }
    return f.n;
}

/* Σ over nb ≤ 4 planes of 2^p · the set bits of x in plane p, for two words
 * (bytes: at most 8 · 15). */
static inline uint8x16_t planes4(uint8x16_t x, const uint64_t *plane, size_t pad) {
    uint8x16_t v = vcntq_u8(vandq_u8(x, vld1q_u8((const uint8_t *)(plane + 3 * pad))));
    for (int p = 2; p >= 0; p--) v = vaddq_u8(vaddq_u8(v, v), vcntq_u8(vandq_u8(x, vld1q_u8((const uint8_t *)(plane + (size_t)p * pad)))));
    return v;
}

/* The words of a code from w on, two or (the last) one. */
static inline uint8x16_t words2(const uint8_t *code, uint32_t left) {
    if (left >= 2) return vld1q_u8(code);
    return vcombine_u8(vld1_u8(code), vcreate_u8(0));
}

/* scan_words: the same operations, so the same numbers. */
uint32_t neon_scan_rows(const BitQuery *b, const uint8_t *codes, uint32_t n, float base, float slack, float lim, uint32_t *out,
                        float *est, float *low) {
    uint32_t o = 0;
    for (uint32_t i = 0; i < n; i++, codes += b->stride) {
        __builtin_prefetch(codes + 16 * 64);
        uint16x8_t s = vdupq_n_u16(0);
        for (uint32_t w = 0; w < b->words; w += 2) s = vpadalq_u8(s, planes4(words2(codes + 8 * (size_t)w, b->words - w), b->plane + w, b->pad));
        const uint32_t u = vaddlvq_u16(s);
        BitNum m;
        memcpy(&m, codes + 8 * (size_t)b->words, sizeof m);
        const float d = base + m.b - m.a * (b->step * (2.0f * (float)u - 15.0f * m.ones) + b->zero), l = d - slack * m.err;
        out[o] = i, est[o] = d, low[o] = l;
        o += l <= lim;
    }
    return o;
}

/* Σ of 2^p · bits over the 3 planes from p0 on (bytes: at most 8 · 7). */
static inline uint8x16_t planes3(uint8x16_t x, const uint8x16_t q[3]) {
    const uint8x16_t c2 = vcntq_u8(vandq_u8(x, q[2])), c1 = vcntq_u8(vandq_u8(x, q[1])), c0 = vcntq_u8(vandq_u8(x, q[0]));
    const uint8x16_t t = vaddq_u8(vaddq_u8(c2, c2), c1);
    return vaddq_u8(vaddq_u8(t, t), c0);
}

uint32_t neon_refine(const BitQuery *b, const uint8_t *code, const uint8_t *code2) {
    /* the low and the high three planes; the signs and high bits (2 · signs
     * + high: bytes up to 168), and the low bits */
    uint16x8_t a[2], c[2];
    a[0] = a[1] = c[0] = c[1] = vdupq_n_u16(0);
    const uint8_t *low = code2 + 8 * (size_t)b->words;
    for (uint32_t w = 0; w < b->words; w += 2) {
        const uint32_t left = b->words - w;
        const uint8x16_t x = words2(code + 8 * (size_t)w, left), h = words2(code2 + 8 * (size_t)w, left), l = words2(low + 8 * (size_t)w, left);
        for (int g = 0; g < 2; g++) {
            uint8x16_t q[3];
            for (int p = 0; p < 3; p++) q[p] = vld1q_u8((const uint8_t *)(b->plane2 + w + (size_t)(3 * g + p) * b->pad));
            const uint8x16_t s = planes3(x, q);
            a[g] = vpadalq_u8(a[g], vaddq_u8(vaddq_u8(s, s), planes3(h, q)));
            c[g] = vpadalq_u8(c[g], planes3(l, q));
        }
    }
    return 2 * (vaddlvq_u16(a[0]) + 8 * vaddlvq_u16(a[1])) + vaddlvq_u16(c[0]) + 8 * vaddlvq_u16(c[1]);
}

#else
typedef int ivf_neon_unused; /* (a source file needs a declaration) */
#endif
