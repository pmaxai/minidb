/* Multi-head self-attention with ARMv8.6's bf16 matrix products (BFMMLA):
 * see neon_attention.h. As on AMX tiles (amx_attention.c) a query is a
 * column: for 8 queries at a time K·Qᵀ gives the scores, the softmax works
 * on the numbers as they lie, and their exponentials are an input of the
 * product with V; they are not divided by their sum there, the results are.
 *
 * Everything that is multiplied lies in panels: 8 rows, 4 numbers of each
 * at a time (a step), two rows in a register: [row 2p | row 2p + 1]. The
 * product of two such registers is a 2 × 2 corner of the results. */
#include "neon_attention.h"

#include "neon.h"

#if defined(HAVE_NEON) && defined(NEON_BF16)
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "util.h"

#ifdef NEON_MODEL
#include "../unittests/neon_model.h"
#else
#include <arm_neon.h>
#endif

enum { STEP = 32, CORNERS = 64 }; /* numbers of a step; of a product of two panels (16 corners) */

NEON_BF16_FN static inline void put_pair(uint16_t *to, float32x4_t a, float32x4_t b) {
    vst1q_u16(to, vreinterpretq_u16_bf16(vcvtq_high_bf16_f32(vcvtq_low_bf16_f32(a), b)));
}

/* out: the products of x's 8 rows with w's, corner (p, c) at 4·(4p + c):
 * rows 2p and 2p + 1 with rows 2c and 2c + 1. */
#define EACH_X(DO, c) DO(0, c) DO(1, c) DO(2, c) DO(3, c)
#define CORNERS_OF(DO) EACH_X(DO, 0) EACH_X(DO, 1) EACH_X(DO, 2) EACH_X(DO, 3)
#define START(p, c) float32x4_t s##p##c = vdupq_n_f32(0);
#define ADD(p, c) s##p##c = vbfmmlaq_f32(s##p##c, x##p, wc);
#define STORE(p, c) vst1q_f32(out + 16 * p + 4 * c, s##p##c);
#define LOAD_BF(at) vreinterpretq_bf16_u16(vld1q_u16(at))
/* (not all loads first: that takes more registers than there are) */
#define COLUMN(c) { const bfloat16x8_t wc = LOAD_BF(w + 8 * c); EACH_X(ADD, c) __asm__ volatile("" ::: "memory"); }
NEON_BF16_FN static void panels(const uint16_t *x, const uint16_t *w, int steps, float *out) {
    CORNERS_OF(START)
    for (; steps > 0; steps--, x += STEP, w += STEP) {
        const bfloat16x8_t x0 = LOAD_BF(x), x1 = LOAD_BF(x + 8), x2 = LOAD_BF(x + 16), x3 = LOAD_BF(x + 24);
        COLUMN(0) COLUMN(1) COLUMN(2) COLUMN(3)
    }
    CORNERS_OF(STORE)
}

/* The first `have` of 4 numbers, then zeros. */
static inline float32x4_t some4(const float *x, int have) {
    if (have >= 4) return vld1q_f32(x);
    float v[4] = {0};
    for (int i = 0; i < have; i++) v[i] = x[i];
    return vld1q_f32(v);
}

/* n ≤ 8 rows of len numbers, `row` apart, as a panel. */
NEON_BF16_FN static void rows_panel(const float *x, size_t row, int n, int len, uint16_t *to) {
    for (int i = 0; i < len; i += 4, to += STEP) {
        for (int p = 0; p < 4; p++) {
            const float *a = x + (size_t)(2 * p) * row + i;
            put_pair(to + 8 * p, some4(a, 2 * p < n ? len - i : 0), some4(a + row, 2 * p + 1 < n ? len - i : 0));
        }
    }
}

/* The same of 8 columns (`have` of them are there) of n ≤ 4 rows: a step. */
NEON_BF16_FN static void columns_step(const float *x, size_t row, int n, int have, uint16_t *to) {
    for (int half = 0; half < 2; half++) {
        float32x4_t r[4];
        for (int i = 0; i < 4; i++) r[i] = some4(x + (size_t)i * row + 4 * half, i < n ? have - 4 * half : 0);
        const float32x4_t a = vzip1q_f32(r[0], r[2]), b = vzip2q_f32(r[0], r[2]), c = vzip1q_f32(r[1], r[3]), d = vzip2q_f32(r[1], r[3]);
        put_pair(to + 16 * half, vzip1q_f32(a, c), vzip2q_f32(a, c));
        put_pair(to + 16 * half + 8, vzip1q_f32(b, d), vzip2q_f32(b, d));
    }
}

/* 2^y for −126 ≤ y ≤ 0, relative error ≤ 1.8e-3 (amx_attention.c's
 * quadratic; bf16 rounds to 2e-3). */
static inline float32x4_t exp2_rough(float32x4_t y) {
    const float32x4_t whole = vrndmq_f32(y), f = vsubq_f32(y, whole);
    float32x4_t p = vfmaq_f32(vdupq_n_f32(0.65763219f), f, vdupq_n_f32(0.33718353f));
    p = vfmaq_f32(vdupq_n_f32(1.00172792f), p, f);
    return vreinterpretq_f32_s32(vaddq_s32(vreinterpretq_s32_f32(p), vshlq_n_s32(vcvtnq_s32_f32(whole), 23)));
}

/* s: the scores of 8 queries (a corner's columns) for the keys' panels.
 * Their exponentials, each query's times the same number, go to P as a
 * panel of queries, a step for 4 keys; inv: 1 / the sums. */
NEON_BF16_FN static void softmax8(const float *s, int kp, float scale, uint16_t *P, float inv[8]) {
    const float32x4_t k = vdupq_n_f32(scale * 1.44269504088896341f), low = vdupq_n_f32(-126);
    float32x4_t sums[4];
    for (int c = 0; c < 4; c++) { /* two queries */
        const float *const at = s + 4 * c, *const end = at + (size_t)kp * CORNERS;
        uint16_t *to = P + 8 * c;
        float32x4_t m0 = vld1q_f32(at), m1 = m0, s0 = vdupq_n_f32(0), s1 = s0;
        for (const float *x = at; x < end; x += 32) m0 = vmaxq_f32(m0, vld1q_f32(x)), m1 = vmaxq_f32(m1, vld1q_f32(x + 16));
        m0 = vmaxq_f32(m0, m1);
        const float32x4_t most = vmaxq_f32(m0, vextq_f32(m0, m0, 2)); /* (both keys' of a corner) */
        for (const float *x = at; x < end; x += 32, to += STEP) { /* 4 keys */
            const float32x4_t a = exp2_rough(vmaxq_f32(vmulq_f32(vsubq_f32(vld1q_f32(x), most), k), low));
            const float32x4_t b = exp2_rough(vmaxq_f32(vmulq_f32(vsubq_f32(vld1q_f32(x + 16), most), k), low));
            s0 = vaddq_f32(s0, a);
            s1 = vaddq_f32(s1, b);
            put_pair(to, vuzp1q_f32(a, b), vuzp2q_f32(a, b));
        }
        sums[c] = vaddq_f32(s0, s1);
    }
    for (int c = 0; c < 4; c += 2) {
        const float32x4_t a = sums[c], b = sums[c + 1];
        const float32x4_t lo = vcombine_f32(vget_low_f32(a), vget_low_f32(b)), hi = vcombine_f32(vget_high_f32(a), vget_high_f32(b));
        vst1q_f32(inv + 2 * c, vdivq_f32(vdupq_n_f32(1), vaddq_f32(lo, hi)));
    }
}

/* Where a head's keys and values lie in the room: the keys' panels, then
 * those of the values' columns, with a step for 4 keys. */
typedef struct Room {
    int dh, ks, kp, vp; /* numbers of a head; steps of a key, panels of keys and of values */
    size_t k, head;     /* numbers of the keys, of both */
} Room;

static Room room_of(int T, int H, int heads) {
    Room r = {.dh = H / heads, .kp = (T + 7) / 8};
    r.ks = (r.dh + 3) / 4, r.vp = (r.dh + 7) / 8;
    r.k = (size_t)r.kp * (size_t)r.ks * STEP;
    r.head = r.k + (size_t)r.vp * (size_t)r.kp * 2 * STEP;
    return r;
}

/* Rows t0 ≤ t < t1 of one head, which start at k and v; t0 is a multiple
 * of 8, t1 too or all there are. */
static void head_keys(uint16_t *to, const float *k, const float *v, int H, Room r, int t0, int t1) {
    const size_t row = (size_t)H;
    for (int t = t0; t < t1; t += 8) {
        const size_t at = (size_t)(t - t0) * row;
        const int n = t1 - t < 8 ? t1 - t : 8;
        rows_panel(k + at, row, n, r.dh, to + (size_t)(t / 8) * (size_t)r.ks * STEP);
        for (int c = 0; c < r.vp; c++) {
            uint16_t *p = to + r.k + ((size_t)c * (size_t)r.kp * 2 + (size_t)(t / 4)) * STEP;
            columns_step(v + at + 8 * c, row, n, r.dh - 8 * c, p);
            columns_step(v + at + 4 * row + 8 * c, row, n - 4, r.dh - 8 * c, p + STEP);
        }
    }
}

size_t neon_keys_room(int T, int H, int heads) { return room_of(T, H, heads).head * (size_t)heads * sizeof(uint16_t); }

void neon_keys(void *room, const float *K, const float *V, int T, int H, int heads, int t0, int t1) {
    const Room r = room_of(T, H, heads);
    for (int h = 0; h < heads; h++) {
        const size_t off = (size_t)h * (size_t)r.dh;
        head_keys((uint16_t *)room + r.head * (size_t)h, K + off, V + off, H, r, t0, t1);
    }
}

void neon_attention(const Attention *a, int h0, int h1, int q0, int q1) {
    const int T = a->T, H = a->H;
    const Room r = room_of(T, H, a->heads);
    const size_t row = (size_t)H;
    float *S = xaligned(sizeof(float) * (size_t)r.kp * CORNERS, 0);
    uint16_t *P = xaligned(sizeof(uint16_t) * (size_t)(2 * r.kp + r.ks) * STEP, 0), *Q = P + (size_t)r.kp * 2 * STEP;
    uint16_t *own = a->keys ? NULL : xaligned(r.head * sizeof(uint16_t), 0); /* one head's */
    const float scale = 1.0f / sqrtf((float)r.dh);
    for (int h = h0; h < h1; h++) {
        const size_t off = (size_t)h * (size_t)r.dh;
        const uint16_t *keys = own ? own : (const uint16_t *)a->keys + r.head * (size_t)h;
        if (own) head_keys(own, a->K + off, a->V + off, H, r, 0, T);
        for (int from = q0; from < q1; from += 8) {
            const int n = q1 - from < 8 ? q1 - from : 8;
            rows_panel(a->Q + (size_t)(from - q0) * row + off, row, n, r.dh, Q);
            for (int p = 0; p < r.kp; p++) panels(keys + (size_t)p * (size_t)r.ks * STEP, Q, r.ks, S + (size_t)p * CORNERS);
            for (int t = T; t < 8 * r.kp; t++) { /* (there are no such keys) */
                for (int q = 0; q < 8; q++) S[(size_t)(t / 2) * 16 + (size_t)(q / 2 * 4 + t % 2 * 2 + q % 2)] = -INFINITY;
            }
            _Alignas(16) float inv[8], c[CORNERS];
            softmax8(S, r.kp, scale, P, inv);
            for (int v = 0; v < r.vp; v++) {
                panels(P, keys + r.k + (size_t)v * (size_t)r.kp * 2 * STEP, 2 * r.kp, c);
                const size_t here = (size_t)(r.dh - 8 * v < 8 ? r.dh - 8 * v : 8);
                for (int q = 0; q < n; q++) { /* (a query's numbers are a half of each of its corners) */
                    const float *at = c + q / 2 * 16 + q % 2 * 2;
                    const float32x4_t lo = vcombine_f32(vld1_f32(at), vld1_f32(at + 4)), hi = vcombine_f32(vld1_f32(at + 8), vld1_f32(at + 12));
                    float *to = a->ctx + (size_t)(from - q0 + q) * row + off + 8 * v, last[8];
                    float *put = here == 8 ? to : last;
                    vst1q_f32(put, vmulq_n_f32(lo, inv[q]));
                    vst1q_f32(put + 4, vmulq_n_f32(hi, inv[q]));
                    if (here < 8) memcpy(to, last, here * sizeof(float));
                }
            }
        }
    }
    free(own);
    free(P);
    free(S);
}

#else
void neon_attention(const Attention *a, int h0, int h1, int q0, int q1) { (void)a, (void)h0, (void)h1, (void)q0, (void)q1; }
size_t neon_keys_room(int T, int H, int heads) { return (void)T, (void)H, (void)heads, 0; }
void neon_keys(void *room, const float *K, const float *V, int T, int H, int heads, int t0, int t1) {
    (void)room, (void)K, (void)V, (void)T, (void)H, (void)heads, (void)t0, (void)t1;
}
#endif
