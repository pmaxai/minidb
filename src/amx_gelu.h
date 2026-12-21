/* GELU in 16 floats at once, for the tile kernels (amx.c, amx8.c). */
#ifndef MINIDB_AMX_GELU_H
#define MINIDB_AMX_GELU_H

#include <immintrin.h>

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

#endif
