/* 8-bit products on AMX tiles, and with AVX-512 VNNI where there are
 * none: see mat8.h, mat8_int.h. */
#include "mat8_int.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#if defined(__x86_64__) && defined(__linux__)
#include <cpuid.h>
#include <immintrin.h>
#include "amx_simd.h"

#define M8_FN __attribute__((target("avx512f,avx512bw,avx512vl,avx512dq,avx512vnni")))
#define TILE_FN __attribute__((target("amx-tile,amx-int8,avx512f,avx512bw,avx512vl,avx512dq,avx512vnni")))

/* Φ (the normal distribution's) as a line in each of 31 pieces of a
 * quarter around 0, 0 below and 1 above: |error| < 1e-3, a tenth of a
 * step of the 8 bits GELU(x) = x·Φ(x) goes into; in units of that step. */
static _Alignas(64) float phi_at0[32], phi_slope[32];

static void phi_init(void) {
    for (int i = 0; i < 32; i++) {
        const double c = (i - 16) / 4.0, h = 0.125, d = exp(-c * c / 2) * 0.3989422804014327;
        phi_slope[i] = i <= 1 || i == 31 ? 0 : (float)(d * (double)GELU_UNIT);
        const double at0 = 0.5 * erfc(-c / 1.4142135623730951) - d * c - c * d * h * h / 4;
        phi_at0[i] = i <= 1 ? 0 : (float)((i == 31 ? 1 : at0) * (double)GELU_UNIT);
    }
}

/* ---- the weights ---- */

M8_FN static inline __mmask16 first16(int n) { return n >= 16 ? (__mmask16)0xffff : n > 0 ? (__mmask16)((1u << n) - 1u) : 0; }

/* The largest size among n floats, *squares the sum of their squares. A
 * model is read here for the first time: line by line well ahead. */
M8_FN static float largest(const float *x, int n, float *squares) {
    enum { AHEAD = 1024 }; /* floats */
    __m512 m[4], s[4];
    for (int j = 0; j < 4; j++) m[j] = s[j] = _mm512_setzero_ps();
    for (int i = 0; i < n; i += 64) {
        for (int j = 0; j < 4; j++) {
            __builtin_prefetch((const char *)(x + i + 16 * j) + AHEAD * sizeof(float));
            const __m512 v = _mm512_maskz_loadu_ps(first16(n - i - 16 * j), x + i + 16 * j);
            m[j] = _mm512_max_ps(m[j], _mm512_abs_ps(v));
            s[j] = _mm512_fmadd_ps(v, v, s[j]);
        }
    }
    *squares = _mm512_reduce_add_ps(_mm512_add_ps(_mm512_add_ps(s[0], s[1]), _mm512_add_ps(s[2], s[3])));
    return _mm512_reduce_max_ps(_mm512_max_ps(_mm512_max_ps(m[0], m[1]), _mm512_max_ps(m[2], m[3])));
}

/* 64 floats at x (n of them there) times inv, rounded, as bytes (−128 …
 * 127: larger ones are cut off). */
M8_FN static inline __m512i bytes64(const float *x, int n, __m512 inv) {
    __m512 v0, v1, v2, v3;
    if (n >= 64) {
        v0 = _mm512_loadu_ps(x), v1 = _mm512_loadu_ps(x + 16), v2 = _mm512_loadu_ps(x + 32), v3 = _mm512_loadu_ps(x + 48);
    } else {
        v0 = _mm512_maskz_loadu_ps(first16(n), x), v1 = _mm512_maskz_loadu_ps(first16(n - 16), x + 16);
        v2 = _mm512_maskz_loadu_ps(first16(n - 32), x + 32), v3 = _mm512_maskz_loadu_ps(first16(n - 48), x + 48);
    }
    const __m512i i0 = _mm512_cvtps_epi32(_mm512_mul_ps(v0, inv)), i1 = _mm512_cvtps_epi32(_mm512_mul_ps(v1, inv));
    const __m512i i2 = _mm512_cvtps_epi32(_mm512_mul_ps(v2, inv)), i3 = _mm512_cvtps_epi32(_mm512_mul_ps(v3, inv));
    const __m512i b = _mm512_packs_epi16(_mm512_packs_epi32(i0, i1), _mm512_packs_epi32(i2, i3));
    return _mm512_permutexvar_epi32(_mm512_setr_epi32(0, 4, 8, 12, 1, 5, 9, 13, 2, 6, 10, 14, 3, 7, 11, 15), b);
}

M8_FN static void pack(Mat8 *m, const float *W) {
    const size_t in = (size_t)m->in;
    for (int ob = 0; ob < m->ob; ob++) {
        int8_t *dst = m->tiles + (size_t)ob * (size_t)m->kb * TILE;
        __m512 inv[16];
        for (int j = 0; j < 16; j++) {
            const int o = 16 * ob + j;
            float squares = 0;
            const float s = o < m->out ? largest(W + (size_t)o * in, m->in, &squares) / 127 : 0;
            m->scale[o] = s;
            if (squares > 0) m->noise += s * s / 12 * (float)in / squares / (float)m->out;
            inv[j] = _mm512_set1_ps(s > 0 ? 1 / s : 0);
        }
        __m512i sum = _mm512_setzero_si512();
        for (int k = 0; k < m->kb; k++) {
            __m512i r[16];
            for (int j = 0; j < 16; j++) {
                const int o = 16 * ob + j;
                r[j] = o < m->out ? bytes64(W + (size_t)o * in + 64 * (size_t)k, m->in - 64 * k, inv[j]) : _mm512_setzero_si512();
            }
            amx_transpose16(r);
            for (int q = 0; q < 16; q++) {
                _mm512_store_si512((void *)(dst + (size_t)k * TILE + 64 * (size_t)q), r[q]);
                sum = _mm512_dpbusd_epi32(sum, _mm512_set1_epi8(1), r[q]);
            }
        }
        _mm512_storeu_si512((void *)(m->sum + 16 * ob), sum);
    }
}

/* ---- the inputs ---- */

/* The largest size of the n numbers at x, and their sizes' sum (four
 * sums side by side: one would wait for its last addition). */
M8_FN static float sizes(const float *x, int n, float *total) {
    __m512 m0 = _mm512_setzero_ps(), m1 = m0, m2 = m0, m3 = m0, s0 = m0, s1 = m0, s2 = m0, s3 = m0;
#define SIZE(M, S, K) { \
        const __m512 v = _mm512_abs_ps(_mm512_loadu_ps(x + i + 16 * K)); \
        M = _mm512_max_ps(M, v); \
        S = _mm512_add_ps(S, v); \
    }
    const int whole = n / 64 * 64;
    for (int i = 0; i < whole; i += 64) { SIZE(m0, s0, 0) SIZE(m1, s1, 1) SIZE(m2, s2, 2) SIZE(m3, s3, 3) }
#undef SIZE
    for (int i = whole; i < n; i += 16) {
        const __m512 v = _mm512_abs_ps(_mm512_maskz_loadu_ps(first16(n - i), x + i));
        m0 = _mm512_max_ps(m0, v);
        s0 = _mm512_add_ps(s0, v);
    }
    *total = _mm512_reduce_add_ps(_mm512_add_ps(_mm512_add_ps(s0, s1), _mm512_add_ps(s2, s3)));
    return _mm512_reduce_max_ps(_mm512_max_ps(_mm512_max_ps(m0, m1), _mm512_max_ps(m2, m3)));
}

M8_FN static inline void act_rows(Act8 *a, const float *X, const __m512i flip) {
    const int in = a->in;
    for (int t = 0; t < a->T; t++) {
        const float *x = X + (size_t)t * (size_t)in;
        float total;
        const float most = sizes(x, in, &total), cut = CUT * total / (float)in;
        const float s = (most > cut ? cut : most) / 127;
        const __m512 inv = _mm512_set1_ps(s > 0 ? 1 / s : 0);
        a->scale[t] = s;
        if (most > cut) {
            for (int i = 0; i < in; i += 16) {
                const __m512i v = _mm512_cvtps_epi32(_mm512_mul_ps(_mm512_maskz_loadu_ps(first16(in - i), x + i), inv));
                const __m512i by = _mm512_sub_epi32(v, _mm512_max_epi32(_mm512_min_epi32(v, _mm512_set1_epi32(127)), _mm512_set1_epi32(-128)));
                unsigned over = _mm512_test_epi32_mask(by, by);
                if (!over) continue;
                int32_t b[16];
                _mm512_storeu_si512((void *)b, by);
                for (; over; over &= over - 1) act8_found(a, t, i + __builtin_ctz(over), b[__builtin_ctz(over)]);
            }
        }
        for (int i = 0; i < in; i += 64) {
            _mm512_store_si512((void *)act8_line(a, t, i / 64), _mm512_xor_si512(bytes64(x + i, in - i, inv), flip));
        }
    }
}

/* ---- the product ---- */

/* The weights of input j for the 16 outputs whose tiles start at w. */
M8_FN static inline __m512i weights_of(const int8_t *w, int j) {
    const unsigned u = (unsigned)j;
    const __m512i line = _mm512_load_si512((const void *)(w + (size_t)(u / 64) * TILE + (size_t)(u % 64 / 4) * 64));
    return _mm512_srai_epi32(_mm512_sll_epi32(line, _mm_cvtsi32_si128((int)(24 - 8 * (u % 4)))), 24);
}

/* The numbers of 16 rows' sums that went beyond a byte. */
M8_FN static __attribute__((noinline)) void find_over(const int32_t *g, int rows, __mmask16 mk, int t, int c0, Out *o) {
    for (int i = 0; i < rows; i++) {
        unsigned over = _mm512_mask_cmpgt_epi32_mask(mk, _mm512_load_si512((const void *)(g + 16 * i)), _mm512_set1_epi32(255));
        for (; over; over &= over - 1) {
            const int j = __builtin_ctz(over);
            vec_push(&o->found, ((Extra){t + i, c0 + j, g[16 * i + j] - 255}));
        }
    }
}

/* The sums (s, changed) of `rows` rows from t0 on and output block cb, with
 * what was cut off, the scales and the bias, go to o. `pairs`, `whole` (all
 * 16 outputs exist) and `gelu` are constants where it is called: a loop of
 * its own for each. */
M8_FN static inline __attribute__((always_inline)) void put_rows(const Mat8 *m, const Act8 *a, int32_t *s, int t0, int rows,
                                                                 int cb, const float *b, Out *o, const int pairs,
                                                                 const bool whole, const bool gelu) {
    const int c0 = cb * 16;
    const __mmask16 mk = whole ? (__mmask16)0xffff : first16(m->out - c0);
    const __m512 sw = _mm512_loadu_ps(m->scale + c0);
    __m512 bias = _mm512_maskz_loadu_ps(mk, b + c0);
    if (a->gelu) bias = _mm512_fnmadd_ps(_mm512_mul_ps(_mm512_cvtepi32_ps(_mm512_loadu_si512((const void *)(m->sum + c0))), sw), _mm512_set1_ps(GELU_LOW), bias);
    __m512i hot[HOT / 2];
    const int8_t *w = m->tiles + (size_t)cb * (size_t)m->kb * TILE;
    for (int p = 0; p < pairs; p++) {
        const __m512i w0 = weights_of(w, a->hot[2 * p]);
        const __m512i w1 = 2 * p + 1 < a->nhot ? weights_of(w, a->hot[2 * p + 1]) : _mm512_setzero_si512();
        hot[p] = _mm512_mask_blend_epi16(0xAAAAAAAAu, w0, _mm512_slli_epi32(w1, 16));
    }
    const __m512 a0 = _mm512_load_ps(phi_at0), a1 = _mm512_load_ps(phi_at0 + 16);
    const __m512 s0 = _mm512_load_ps(phi_slope), s1 = _mm512_load_ps(phi_slope + 16);
    const __m512 low = _mm512_set1_ps(GELU_LOW * GELU_UNIT), end = _mm512_set1_ps(3.87f), four = _mm512_set1_ps(4);
    const __m512 mid = _mm512_set1_ps(12582912 + 16);
    __m512i most = _mm512_setzero_si512();
    const char *hotby = (const char *)(a->hotby + (size_t)t0 * HOT);
    const float *scale = a->scale + t0;
    float *y = gelu ? NULL : o->Y + (size_t)t0 * (size_t)m->out + (size_t)c0;
    uint8_t *y8 = gelu ? act8_line(o->next, t0, c0 / 64) + c0 % 64 : NULL; /* (on tiles t0 starts one) */
    const size_t step = gelu ? o->next->row : 0;
    for (int i = 0; i < rows; i++) {
        __m512i v = _mm512_load_si512((const void *)(s + i * 16));
        for (int p = 0; p < pairs; p++) {
            int32_t by;
            memcpy(&by, hotby + (size_t)i * HOT * sizeof(int16_t) + 4 * (size_t)p, sizeof by);
            v = _mm512_dpwssd_epi32(v, hot[p], _mm512_set1_epi32(by));
        }
        const __m512 x = _mm512_fmadd_ps(_mm512_mul_ps(_mm512_cvtepi32_ps(v), _mm512_set1_ps(scale[i])), sw, bias);
        if (!gelu) {
            if (whole) _mm512_storeu_ps(y, x);
            else _mm512_mask_storeu_ps(y, mk, x);
            y += m->out;
            continue;
        }
        /* GELU in units of the next inputs' scale: x·Φ(x), Φ from the
         * piece nearest to x, whose number the low bits get (all that
         * vpermi2ps reads) */
        const __m512 near = _mm512_range_ps(x, end, 2); /* the smaller size with x's sign */
        const __m512i n = _mm512_castps_si512(_mm512_fmadd_ps(near, four, mid));
        const __m512 phi = _mm512_fmadd_ps(near, _mm512_permutex2var_ps(s0, n, s1), _mm512_permutex2var_ps(a0, n, a1));
        const __m512i g = _mm512_cvtps_epi32(_mm512_fmadd_ps(x, phi, low));
        most = _mm512_max_epi32(most, g);
        _mm512_store_si512((void *)(s + i * 16), g);
        if (whole) _mm_store_si128((__m128i *)(void *)(y8 + step * (size_t)i), _mm512_cvtusepi32_epi8(g));
        else _mm_mask_storeu_epi8(y8 + step * (size_t)i, mk, _mm512_cvtusepi32_epi8(g));
    }
    if (gelu && _mm512_mask_cmpgt_epi32_mask(mk, most, _mm512_set1_epi32(255))) find_over(s, rows, mk, t0, c0, o);
}

M8_FN static void put(const Mat8 *m, const Act8 *a, int32_t *s, int t0, int rows, int cb, const float *b, Out *o) {
    const int8_t *w = m->tiles + (size_t)cb * (size_t)m->kb * TILE;
    for (int e = a->first[t0]; e < a->first[t0 + rows]; e++) { /* the few cut off that are not hot */
        const Extra *x = &a->extra[e];
        void *at = s + 16 * (x->t - t0);
        _mm512_store_si512(at, _mm512_dpwssd_epi32(_mm512_load_si512(at), weights_of(w, x->j), _mm512_set1_epi32(x->by & 0xffff)));
    }
    const int pairs = (a->nhot + 1) / 2;
    if (m->out - cb * 16 < 16) {
        put_rows(m, a, s, t0, rows, cb, b, o, pairs, false, !o->Y);
    } else if (o->Y) {
        if (pairs == 0) put_rows(m, a, s, t0, rows, cb, b, o, 0, true, false);
        else if (pairs == 1) put_rows(m, a, s, t0, rows, cb, b, o, 1, true, false);
        else put_rows(m, a, s, t0, rows, cb, b, o, 2, true, false);
    } else {
        if (pairs == 0) put_rows(m, a, s, t0, rows, cb, b, o, 0, true, true);
        else if (pairs == 1) put_rows(m, a, s, t0, rows, cb, b, o, 1, true, true);
        else put_rows(m, a, s, t0, rows, cb, b, o, 2, true, true);
    }
}

/* ---- on tiles ---- */

/* The sums of one or two blocks of 16 rows (x0, x1) with one or two of 16
 * outputs (w0, w1). */
#define SUMS(DP) \
    for (int k = 0; k < kb; k++) { \
        _tile_loadd(4, x0 + (size_t)k * TILE, 64); \
        _tile_loadd(6, w0 + (size_t)k * TILE, 64); \
        DP(0, 4, 6); \
        if (two_c) { \
            _tile_loadd(7, w1 + (size_t)k * TILE, 64); \
            DP(1, 4, 7); \
        } \
        if (two_r) { \
            _tile_loadd(5, x1 + (size_t)k * TILE, 64); \
            DP(2, 5, 6); \
            if (two_c) DP(3, 5, 7); \
        } \
    }

/* The sums of 2 × 2 blocks from row block rb and output block cb. */
typedef struct Block {
    _Alignas(64) int32_t s[4][256];
    int rb, cb;
    bool two_r, two_c;
} Block;

TILE_FN static void put_block(const Mat8 *m, const Act8 *a, Block *k, const float *b, Out *o) {
    const int t0 = k->rb * 16, t1 = t0 + 16, r0 = a->T - t0 < 16 ? a->T - t0 : 16, r1 = a->T - t1 < 16 ? a->T - t1 : 16;
    put(m, a, k->s[0], t0, r0, k->cb, b, o);
    if (k->two_c) put(m, a, k->s[1], t0, r0, k->cb + 1, b, o);
    if (k->two_r) put(m, a, k->s[2], t1, r1, k->cb, b, o);
    if (k->two_r && k->two_c) put(m, a, k->s[3], t1, r1, k->cb + 1, b, o);
}

/* A block's sums are put out while the tiles are busy with the next block:
 * right after the tiles stored them, vector instructions would wait for
 * them (16 rows or fewer: a quarter faster than at once). */
TILE_FN static void product_tiles(const Mat8 *m, const Act8 *a, const float *b, int o0, int o1, Out *o) {
    enum { CHUNK = 4 }; /* row blocks that pass while a pair of output blocks stays in the cache (amx.c) */
    const int nrb = (a->T + 15) / 16, cb0 = o0 / 16, cb1 = (o1 + 15) / 16, kb = m->kb;
    const size_t block = (size_t)kb * TILE;
    Block blocks[2], *now = &blocks[0], *before = NULL;
    if (a->T <= FEW) amx_tiles_on(a->T < 16 ? a->T : 16, a->T > 16 ? a->T - 16 : 16);
    else amx_tiles_on(16, 16);
    for (int rc = 0; rc < nrb; rc += CHUNK) {
        const int rend = rc + CHUNK < nrb ? rc + CHUNK : nrb;
        for (int cb = cb0; cb < cb1; cb += 2) {
            const bool two_c = cb + 1 < cb1;
            const int8_t *w0 = m->tiles + (size_t)cb * block, *w1 = w0 + block;
            for (int rb = rc; rb < rend; rb += 2) {
                const bool two_r = rb + 1 < rend;
                const uint8_t *x0 = a->x + (size_t)rb * block, *x1 = x0 + block;
                now->rb = rb;
                now->cb = cb;
                now->two_r = two_r;
                now->two_c = two_c;
                _tile_zero(0);
                _tile_zero(1);
                _tile_zero(2);
                _tile_zero(3);
                if (a->gelu) SUMS(_tile_dpbusd)
                else SUMS(_tile_dpbssd)
                _tile_stored(0, now->s[0], 64);
                _tile_stored(1, now->s[1], 64);
                _tile_stored(2, now->s[2], 64);
                _tile_stored(3, now->s[3], 64);
                if (before) put_block(m, a, before, b, o);
                before = now;
                now = before == &blocks[0] ? &blocks[1] : &blocks[0];
            }
        }
    }
    _tile_release();
    if (before) put_block(m, a, before, b, o);
}

/* ---- without tiles: AVX-512 VNNI ---- */

/* The sums of R rows (x, row bytes apart) with the outputs of w0 and, if
 * two, w1, from c0 and c1 on, into s0 and s1. Every line of weights is
 * read once for all rows. R and two are constants where it is called. */
#define ROWS(DO) DO(0) DO(1) DO(2) DO(3) DO(4) DO(5) DO(6) DO(7) DO(8) DO(9) DO(10) DO(11)
enum { VNNI_ROWS = 12 };
M8_FN static inline __attribute__((always_inline)) void sums(const uint8_t *x, size_t row, const int8_t *w0, const int8_t *w1, int quads,
                                                             __m512i c0, __m512i c1, int32_t *s0, int32_t *s1, const int R,
                                                             const bool two) {
#define SUM(r) __m512i a##r = c0, b##r = c1;
    ROWS(SUM)
#undef SUM
    for (size_t k = 0; k < (size_t)quads; k++, x += 4) {
        const __m512i v0 = _mm512_load_si512((const void *)(w0 + 64 * k));
        const __m512i v1 = two ? _mm512_load_si512((const void *)(w1 + 64 * k)) : v0;
#define SUM(r) \
        if (R > r) { \
            int32_t four; \
            memcpy(&four, x + r * row, 4); \
            const __m512i in = _mm512_set1_epi32(four); \
            a##r = _mm512_dpbusd_epi32(a##r, in, v0); \
            if (two) b##r = _mm512_dpbusd_epi32(b##r, in, v1); \
        }
        ROWS(SUM)
#undef SUM
    }
#define SUM(r) \
    if (R > r) _mm512_store_si512((void *)(s0 + 16 * r), a##r); \
    if (R > r && two) _mm512_store_si512((void *)(s1 + 16 * r), b##r);
    ROWS(SUM)
#undef SUM
}

M8_FN static void sums_of(const uint8_t *x, size_t row, const int8_t *w0, const int8_t *w1, int quads, __m512i c0, __m512i c1,
                          int32_t *s0, int32_t *s1, int R) {
#define CASE(r) \
    case r + 1: \
        if (w1) sums(x, row, w0, w1, quads, c0, c1, s0, s1, r + 1, true); \
        else sums(x, row, w0, w0, quads, c0, c0, s0, s0, r + 1, false); \
        break;
    switch (R) { ROWS(CASE) }
#undef CASE
}

/* The inputs' bytes are 128 more than they stand for (the instruction
 * takes unsigned ones), so sums start at −128 times the weights' sum. */
M8_FN static __m512i start_of(const Mat8 *m, const Act8 *a, int cb) {
    if (a->gelu) return _mm512_setzero_si512();
    return _mm512_slli_epi32(_mm512_sub_epi32(_mm512_setzero_si512(), _mm512_loadu_si512((const void *)(m->sum + 16 * cb))), 7);
}

M8_FN static void product_vnni(const Mat8 *m, const Act8 *a, const float *b, int o0, int o1, Out *o) {
    _Alignas(64) int32_t s[2][16 * VNNI_ROWS];
    const int cb1 = (o1 + 15) / 16;
    const size_t block = (size_t)m->kb * TILE;
    for (int cb = o0 / 16; cb < cb1; cb += 2) {
        const int8_t *w = m->tiles + (size_t)cb * block;
        const bool two = cb + 1 < cb1;
        const __m512i c0 = start_of(m, a, cb), c1 = two ? start_of(m, a, cb + 1) : c0;
        for (int t = 0; t < a->T; t += VNNI_ROWS) {
            const int rows = a->T - t < VNNI_ROWS ? a->T - t : VNNI_ROWS;
            sums_of(act8_line(a, t, 0), a->row, w, two ? w + block : NULL, m->kb * 16, c0, c1, s[0], s[1], rows);
            put(m, a, s[0], t, rows, cb, b, o);
            if (two) put(m, a, s[1], t, rows, cb + 1, b, o);
        }
    }
}

/* ---- attention without tiles ---- */

/* 2^y for y ≤ 0 (amx_attention.c). */
M8_FN static inline __m512 exp2_neg(__m512 y) {
    y = _mm512_max_ps(y, _mm512_set1_ps(-126.0f));
    const __m512 f = _mm512_reduce_ps(y, _MM_FROUND_TO_NEG_INF | _MM_FROUND_NO_EXC);
    __m512 p = _mm512_fmadd_ps(_mm512_set1_ps(0.07802449f), f, _mm512_set1_ps(0.22606727f));
    p = _mm512_fmadd_ps(p, f, _mm512_set1_ps(0.69583344f));
    p = _mm512_fmadd_ps(p, f, _mm512_set1_ps(0.99992526f));
    return _mm512_scalef_ps(p, y);
}

M8_FN static inline void turn16(const float *x, size_t step, float *to, size_t tostep) {
    __m512i r[16];
    for (size_t i = 0; i < 16; i++) r[i] = _mm512_loadu_si512((const void *)(x + i * step));
    amx_transpose16(r);
    for (size_t i = 0; i < 16; i++) _mm512_store_si512((void *)(to + i * tostep), r[i]);
}

#define VEC_FN M8_FN
#define VW 16
#define VROWS 12
#define VF __m512
#define V_LOAD _mm512_load_ps
#define V_STORE _mm512_store_ps
#define V_SET1 _mm512_set1_ps
#define V_FMA _mm512_fmadd_ps
#define V_SUB _mm512_sub_ps
#define V_MUL _mm512_mul_ps
#define V_ADD _mm512_add_ps
#define V_MAX _mm512_max_ps
#define V_DIV _mm512_div_ps
#define V_EXP2 exp2_neg
#define V_TURN turn16
#include "att_kern.h"

M8_FN static void rows_tiles(Act8 *a, const float *X) { act_rows(a, X, _mm512_setzero_si512()); }
M8_FN static void rows_vnni(Act8 *a, const float *X) { act_rows(a, X, _mm512_set1_epi8(-128)); }

static bool has_vnni(void) {
    return __builtin_cpu_supports("avx512f") && __builtin_cpu_supports("avx512bw") && __builtin_cpu_supports("avx512vl") &&
           __builtin_cpu_supports("avx512dq") && __builtin_cpu_supports("avx512vnni");
}

const Mat8Ops *mat8_avx512(void) {
    static const Mat8Ops ops = {false, pack, rows_vnni, product_vnni, att_run, att_room, att_keys, NULL};
    if (!has_vnni()) return NULL;
    phi_init();
    return &ops;
}

const Mat8Ops *mat8_tiles(void) {
    static const Mat8Ops ops = {true, pack, rows_tiles, product_tiles, amx_attention, amx_keys_room, amx_keys, NULL};
    unsigned a, b, c, d;
    if (!amx_has_tiles() || !has_vnni() || !__get_cpuid_count(7, 0, &a, &b, &c, &d) || !((d >> 25) & 1)) return NULL; /* AMX-INT8 */
    phi_init();
    return &ops;
}
#else
const Mat8Ops *mat8_avx512(void) { return NULL; }
const Mat8Ops *mat8_tiles(void) { return NULL; }
#endif
