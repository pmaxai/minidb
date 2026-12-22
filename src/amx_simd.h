/* Small pieces the tile kernels share (amx.c, mat8_avx512.c, amx_attention.c). */
#ifndef MINIDB_AMX_SIMD_H
#define MINIDB_AMX_SIMD_H

#include <immintrin.h>
#include <stdint.h>
#include <string.h>

/* A tile's bytes. */
enum { AMX_TILE_BYTES = 1024 };

/* Tiles 0–3 for sums (2 × 2 blocks of 16 × 16 numbers: 0 and 1 in the
 * first r0 rows, 2 and 3 in r1 more), 4 (r0) and 5 (r1) for rows of the
 * first matrix, 6 and 7 for the second (all 16 rows); _tile_release() when
 * done. */
__attribute__((target("amx-tile"))) static inline void amx_tiles_on(int r0, int r1) {
    struct {
        uint8_t palette, start;
        uint8_t reserved[14];
        uint16_t colsb[16];
        uint8_t rows[16];
    } c;
    memset(&c, 0, sizeof c);
    c.palette = 1;
    for (int i = 0; i < 8; i++) {
        c.rows[i] = (uint8_t)(i >= 6 ? 16 : i == 2 || i == 3 || i == 5 ? r1 : r0);
        c.colsb[i] = 64;
    }
    _tile_loadconfig(&c);
}

/* GELU (erf form) for inputs of a product in bf16 or 8 bits: erf(z) as
 * z·P(z²) (degree-17 odd least-squares fit on |z| ≤ 3.2, z clamped there;
 * tools/fit_gelu.py): |GELU error| ≤ 7e-5, far below the rounding of the
 * result (bf16: 2^-9 relative). No divide and no exp: about half the
 * operations of the Abramowitz–Stegun form (14% of an embed_docs pass). */
__attribute__((target("avx512f"))) static inline __m512 amx_gelu512(__m512 x) {
    __m512 z = _mm512_mul_ps(x, _mm512_set1_ps(0.70710678118654752f));
    z = _mm512_min_ps(_mm512_max_ps(z, _mm512_set1_ps(-3.2f)), _mm512_set1_ps(3.2f));
    __m512 t = _mm512_mul_ps(z, z);
    __m512 p = _mm512_set1_ps(2.634738827e-08f);
    p = _mm512_fmadd_ps(p, t, _mm512_set1_ps(-1.401429358e-06f));
    p = _mm512_fmadd_ps(p, t, _mm512_set1_ps(3.266254134e-05f));
    p = _mm512_fmadd_ps(p, t, _mm512_set1_ps(-4.426935920e-04f));
    p = _mm512_fmadd_ps(p, t, _mm512_set1_ps(3.921987955e-03f));
    p = _mm512_fmadd_ps(p, t, _mm512_set1_ps(-2.429988049e-02f));
    p = _mm512_fmadd_ps(p, t, _mm512_set1_ps(1.100151762e-01f));
    p = _mm512_fmadd_ps(p, t, _mm512_set1_ps(-3.747107983e-01f));
    p = _mm512_fmadd_ps(p, t, _mm512_set1_ps(1.128180265e+00f));
    const __m512 one = _mm512_set1_ps(1.0f);
    __m512 erf = _mm512_min_ps(_mm512_max_ps(_mm512_mul_ps(z, p), _mm512_set1_ps(-1.0f)), one);
    return _mm512_mul_ps(_mm512_mul_ps(_mm512_set1_ps(0.5f), x), _mm512_add_ps(one, erf));
}

/* r[k] becomes the k-th column of the 16 × 16 matrix of 32-bit units
 * whose rows were r[0..15] (unpacks, then 128-bit lane shuffles). */
__attribute__((target("avx512f"))) static inline void amx_transpose16(__m512i r[16]) {
    __m512i t[16];
    for (int i = 0; i < 16; i += 2) {
        t[i] = _mm512_unpacklo_epi32(r[i], r[i + 1]);
        t[i + 1] = _mm512_unpackhi_epi32(r[i], r[i + 1]);
    }
    for (int i = 0; i < 16; i += 4) {
        r[i] = _mm512_unpacklo_epi64(t[i], t[i + 2]);
        r[i + 1] = _mm512_unpackhi_epi64(t[i], t[i + 2]);
        r[i + 2] = _mm512_unpacklo_epi64(t[i + 1], t[i + 3]);
        r[i + 3] = _mm512_unpackhi_epi64(t[i + 1], t[i + 3]);
    }
    for (int i = 0; i < 16; i += 8) {
        for (int k = 0; k < 4; k++) {
            t[i + k] = _mm512_shuffle_i32x4(r[i + k], r[i + k + 4], 0x88);
            t[i + k + 4] = _mm512_shuffle_i32x4(r[i + k], r[i + k + 4], 0xDD);
        }
    }
    for (int k = 0; k < 8; k++) {
        r[k] = _mm512_shuffle_i32x4(t[k], t[k + 8], 0x88);
        r[k + 8] = _mm512_shuffle_i32x4(t[k], t[k + 8], 0xDD);
    }
}

/* 32 floats from x (n of them valid, the rest zero) as 32 bf16 in order:
 * 16 units of 32 bits holding dims (2r, 2r + 1). */
__attribute__((target("avx512f,avx512bf16"))) static inline __m512i amx_pair32(const float *x, int n) {
    __mmask16 m0 = n >= 16 ? (__mmask16)0xffff : n > 0 ? (__mmask16)((1u << n) - 1u) : 0;
    __mmask16 m1 = n >= 32 ? (__mmask16)0xffff : n > 16 ? (__mmask16)((1u << (n - 16)) - 1u) : 0;
    __m512 lo = _mm512_maskz_loadu_ps(m0, x), hi = _mm512_maskz_loadu_ps(m1, x + 16);
    return (__m512i)_mm512_cvtne2ps_pbh(hi, lo);
}

#endif
