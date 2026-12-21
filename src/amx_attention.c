/* Multi-head self-attention on AMX tiles in bf16: see amx.h.
 *
 * Everything runs sideways: a query is a column. For 32 queries at a time
 * K·Qᵀ gives one row of scores per key, so the softmax works on 16 queries
 * at once without adding up across a register, and the exponentials of two
 * keys next to each other are the tile rows the product with V reads. They
 * are not divided by their sum there; the results are, at the end. All
 * numbers of 32 queries stay in the first two cache levels.
 * (Rows of queries, softmax by rows: 40% more time.) */
#include "amx.h"

#include <math.h>
#include <stdlib.h>

#include "util.h"

#if defined(__x86_64__) && defined(__linux__)
#include <immintrin.h>
#include "amx_simd.h"

#define ATT_FN __attribute__((target("amx-tile,amx-bf16,avx512f,avx512bw,avx512vl,avx512dq,avx512bf16")))
enum { TILE = AMX_TILE_BYTES / 2 }; /* bf16 numbers per tile */

/* 2^y for y ≤ 0, relative error ≤ 8e-5 (a cubic for 2^f, f in [0, 1);
 * bf16 rounds to 2^-9). */
ATT_FN static inline __m512 exp2_neg(__m512 y) {
    y = _mm512_max_ps(y, _mm512_set1_ps(-126.0f));
    const __m512 f = _mm512_reduce_ps(y, _MM_FROUND_TO_NEG_INF | _MM_FROUND_NO_EXC);
    __m512 p = _mm512_fmadd_ps(_mm512_set1_ps(0.07802449f), f, _mm512_set1_ps(0.22606727f));
    p = _mm512_fmadd_ps(p, f, _mm512_set1_ps(0.69583344f));
    p = _mm512_fmadd_ps(p, f, _mm512_set1_ps(0.99992526f));
    return _mm512_scalef_ps(p, y); /* (takes y rounded down) */
}

/* Tiles 0–3 = rows x0, x1 (kb tiles wide, ld numbers apart) times the
 * tiles w0, w1 (x1, w1 may be NULL), stored one after the other per w:
 * x0's 16 rows at s, x1's after them, w1's at s1. */
ATT_FN static inline void product(const uint16_t *x0, const uint16_t *x1, size_t ld, const uint16_t *w0,
                                  const uint16_t *w1, int kb, float *s, float *s1) {
    _tile_zero(0);
    _tile_zero(1);
    _tile_zero(2);
    _tile_zero(3);
    for (int k = 0; k < kb; k++) {
        _tile_loadd(4, x0 + (size_t)k * 32, (long)(ld * 2));
        _tile_loadd(6, w0 + (size_t)k * TILE, 64);
        _tile_dpbf16ps(0, 4, 6);
        if (w1) {
            _tile_loadd(7, w1 + (size_t)k * TILE, 64);
            _tile_dpbf16ps(1, 4, 7);
        }
        if (x1) {
            _tile_loadd(5, x1 + (size_t)k * 32, (long)(ld * 2));
            _tile_dpbf16ps(2, 5, 6);
            if (w1) _tile_dpbf16ps(3, 5, 7);
        }
    }
    _tile_stored(0, s, 64);
    if (w1) _tile_stored(1, s1, 64);
    if (x1) _tile_stored(2, s + 256, 64);
    if (x1 && w1) _tile_stored(3, s1 + 256, 64);
}

/* e^(scale · s) of 16 queries' scores for T keys (a row each) over their
 * largest, as the tiles P (T / 32 of them, a tile row per two keys; what
 * lies past T is left as it is). Returns 1 / the sums. */
ATT_FN static __m512 softmax16(const float *s, int T, float scale, uint16_t *P) {
    __m512 mx = _mm512_load_ps(s);
    for (int t = 1; t < T; t++) mx = _mm512_max_ps(mx, _mm512_load_ps(s + 16 * (size_t)t));
    const __m512 k = _mm512_set1_ps(scale * 1.44269504088896341f), top = _mm512_mul_ps(mx, k);
    const __m512i mix = _mm512_set_epi16(31, 15, 30, 14, 29, 13, 28, 12, 27, 11, 26, 10, 25, 9, 24, 8, 23, 7, 22, 6, 21, 5,
                                         20, 4, 19, 3, 18, 2, 17, 1, 16, 0);
    __m512 sum = _mm512_setzero_ps();
    for (int t = 0; t < T; t += 2) {
        const __m512 a = exp2_neg(_mm512_fmsub_ps(_mm512_load_ps(s + 16 * (size_t)t), k, top));
        __m512 b = _mm512_setzero_ps();
        if (t + 1 < T) b = exp2_neg(_mm512_fmsub_ps(_mm512_load_ps(s + 16 * (size_t)(t + 1)), k, top));
        sum = _mm512_add_ps(sum, _mm512_add_ps(a, b));
        _mm512_store_si512((void *)(P + 16 * (size_t)t), _mm512_permutexvar_epi16(mix, (__m512i)_mm512_cvtne2ps_pbh(b, a)));
    }
    return _mm512_div_ps(_mm512_set1_ps(1), sum);
}

/* The first n numbers of a row. */
ATT_FN static inline __mmask16 first16(int n) { return n >= 16 ? (__mmask16)0xffff : (__mmask16)((1u << n) - 1u); }

ATT_FN static inline void transpose_ps(__m512 r[16]) {
    __m512i t[16];
    for (int i = 0; i < 16; i++) t[i] = _mm512_castps_si512(r[i]);
    amx_transpose16(t);
    for (int i = 0; i < 16; i++) r[i] = _mm512_castsi512_ps(t[i]);
}

/* One head's keys as rows of X (T × dh at K, H apart) and its values
 * turned on their side: Vb's rows are the dims, its columns the keys. */
ATT_FN static void keys_values(const float *K, const float *V, int T, int H, int dh, uint16_t *Kb, size_t ldk, uint16_t *Vb,
                               size_t ldv) {
    for (int t = 0; t < T; t++) {
        const float *k = K + (size_t)t * (size_t)H;
        for (int c = 0; c < dh; c += 32) _mm512_store_si512((void *)(Kb + (size_t)t * ldk + c), amx_pair32(k + c, dh - c));
    }
    for (int d = 0; d < dh; d += 16) {
        const __mmask16 mk = first16(dh - d);
        for (int t = 0; t < T; t += 32) {
            __m512 r[2][16];
            for (int h = 0; h < 2; h++) {
                for (int i = 0; i < 16; i++) {
                    const int key = t + 16 * h + i;
                    r[h][i] = key < T ? _mm512_maskz_loadu_ps(mk, V + (size_t)key * (size_t)H + d) : _mm512_setzero_ps();
                }
                if (t + 16 * h < T) transpose_ps(r[h]);
            }
            for (int i = 0; i < 16; i++) {
                _mm512_store_si512((void *)(Vb + (size_t)(d + i) * ldv + t), (__m512i)_mm512_cvtne2ps_pbh(r[1][i], r[0][i]));
            }
        }
    }
}

ATT_FN static void attention(const float *Q, const float *K, const float *V, int T, int H, int heads, int h0, int h1,
                             float *ctx) {
    const int dh = H / heads, dkb = (dh + 31) / 32, vob = (dh + 15) / 16, tkb = (T + 31) / 32, tob = (T + 15) / 16;
    const size_t ldk = (size_t)dkb * 32, ldv = (size_t)tkb * 32;
    uint16_t *Kb = xaligned((size_t)tob * 16 * ldk * sizeof(uint16_t), 1); /* (zeros past T) */
    uint16_t *Vb = xaligned((size_t)vob * 16 * ldv * sizeof(uint16_t), 1);
    uint16_t *Qt = xaligned(2 * (size_t)dkb * AMX_TILE_BYTES, 0);
    uint16_t *Pt = xaligned(2 * (size_t)tkb * AMX_TILE_BYTES, 1);
    float *S = xaligned(2 * (size_t)tob * AMX_TILE_BYTES, 0), *C = xaligned(2 * (size_t)vob * AMX_TILE_BYTES, 0);
    float *S1 = S + (size_t)tob * 256, *C1 = C + (size_t)vob * 256;
    const float scale = 1.0f / sqrtf((float)dh);
    amx_tiles_on();
    for (int h = h0; h < h1; h++) {
        const size_t off = (size_t)h * (size_t)dh;
        keys_values(K + off, V + off, T, H, dh, Kb, ldk, Vb, ldv);
        for (int q0 = 0; q0 < T; q0 += 32) {
            const int nq = q0 + 16 < T ? 2 : 1; /* blocks of 16 queries */
            for (int b = 0; b < nq; b++) {
                for (int c = 0; c < dkb; c++) {
                    __m512i r[16];
                    for (int i = 0; i < 16; i++) {
                        const int q = q0 + 16 * b + i;
                        r[i] = q < T ? amx_pair32(Q + (size_t)q * (size_t)H + off + 32 * c, dh - 32 * c) : _mm512_setzero_si512();
                    }
                    amx_transpose16(r);
                    uint16_t *qt = Qt + (size_t)(b * dkb + c) * TILE;
                    for (int i = 0; i < 16; i++) _mm512_store_si512((void *)(qt + 32 * i), r[i]);
                }
            }
            const uint16_t *Q1 = nq > 1 ? Qt + (size_t)dkb * TILE : NULL, *P1 = nq > 1 ? Pt + (size_t)tkb * TILE : NULL;
            for (int t = 0; t < tob; t += 2) {
                const uint16_t *k0 = Kb + (size_t)t * 16 * ldk;
                product(k0, t + 1 < tob ? k0 + 16 * ldk : NULL, ldk, Qt, Q1, dkb, S + (size_t)t * 256, S1 + (size_t)t * 256);
            }
            __m512 inv[2];
            inv[0] = softmax16(S, T, scale, Pt);
            if (nq > 1) inv[1] = softmax16(S1, T, scale, Pt + (size_t)tkb * TILE);
            for (int d = 0; d < vob; d += 2) {
                const uint16_t *v0 = Vb + (size_t)d * 16 * ldv;
                product(v0, d + 1 < vob ? v0 + 16 * ldv : NULL, ldv, Pt, P1, tkb, C + (size_t)d * 256, C1 + (size_t)d * 256);
            }
            for (int b = 0; b < nq; b++) {
                for (int d = 0; d < vob; d++) {
                    const float *c = (b ? C1 : C) + (size_t)d * 256;
                    __m512 r[16];
                    for (int i = 0; i < 16; i++) r[i] = _mm512_mul_ps(_mm512_load_ps(c + 16 * i), inv[b]);
                    transpose_ps(r);
                    for (int i = 0; i < 16 && q0 + 16 * b + i < T; i++) {
                        float *to = ctx + (size_t)(q0 + 16 * b + i) * (size_t)H + off + 16 * d;
                        _mm512_mask_storeu_ps(to, first16(dh - 16 * d), r[i]);
                    }
                }
            }
        }
    }
    _tile_release();
    free(Kb);
    free(Vb);
    free(Qt);
    free(Pt);
    free(S);
    free(C);
}

void amx_attention(const float *Q, const float *K, const float *V, int T, int H, int heads, int h0, int h1, float *ctx) {
    if (T > 0 && h0 < h1) attention(Q, K, V, T, H, heads, h0, h1, ctx);
}
#else
void amx_attention(const float *Q, const float *K, const float *V, int T, int H, int heads, int h0, int h1, float *ctx) {
    (void)Q, (void)K, (void)V, (void)T, (void)H, (void)heads, (void)h0, (void)h1, (void)ctx;
}
#endif
