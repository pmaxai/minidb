/* 8-bit products on AMX tiles: see amx8.h. */
#include "amx8.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "amx.h"
#include "util.h"

#if defined(__x86_64__) && defined(__linux__)
#include <cpuid.h>
#include <immintrin.h>
#include "amx_gelu.h"
#define HAVE_AMX 1
#endif

struct Amx8Mat {
    int out, in;
    int ob, kb;     /* blocks of 16 outputs and of 64 inputs */
    int8_t *tiles;  /* tile (o, k) at (o·kb + k)·1024: row r, byte 4n + i holds W[16o + n][64k + 4r + i] */
    float *scale;   /* per output (padded to 16): W = number · scale */
};

/* What a number of row t was cut off by: X[t][j] = its 8 bits + by. */
typedef struct Extra {
    int j;
    float by;
} Extra;

struct Act8 {
    int T, in;
    size_t ld;    /* bytes per row, a multiple of 64 */
    int8_t *x;    /* rows up to a multiple of 16, zero padded */
    float *scale; /* per row */
    int *first;   /* T + 1: row t's extras are extra[first[t]] … */
    VEC(Extra) extra;
};

enum { TILE = 1024 };

void amx8_free(Amx8Mat *m) {
    if (!m) return;
    free(m->tiles);
    free(m->scale);
    free(m);
}

void act8_free(Act8 *a) {
    if (!a) return;
    free(a->x);
    free(a->scale);
    free(a->first);
    vec_free(&a->extra);
    free(a);
}

#ifdef HAVE_AMX
#define A8_FN __attribute__((target("amx-tile,amx-int8,avx512f,avx512bw,avx512vl,avx512dq")))

bool amx8_ready(void) {
    unsigned a, b, c, d;
    return amx_has_tiles() && __get_cpuid_count(7, 0, &a, &b, &c, &d) && ((d >> 25) & 1);
}

/* ---- the weights ---- */

/* r[k] becomes the k-th column of the 16 × 16 matrix of 32-bit units
 * whose rows were r[0..15]. */
A8_FN static void transpose16(__m512i r[16]) {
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

A8_FN static float largest(const float *x, int n) {
    __m512 m = _mm512_setzero_ps();
    for (int i = 0; i < n; i += 16) {
        __mmask16 mk = n - i >= 16 ? (__mmask16)0xffff : (__mmask16)((1u << (n - i)) - 1u);
        m = _mm512_max_ps(m, _mm512_abs_ps(_mm512_maskz_loadu_ps(mk, x + i)));
    }
    return _mm512_reduce_max_ps(m);
}

/* 64 floats at x (n of them there) times inv, rounded, as bytes. */
A8_FN static __m512i bytes64(const float *x, int n, __m512 inv, __m512 top) {
    __m128i part[4];
    for (int p = 0; p < 4; p++) {
        int left = n - 16 * p;
        __mmask16 mk = left >= 16 ? (__mmask16)0xffff : left > 0 ? (__mmask16)((1u << left) - 1u) : 0;
        __m512 v = _mm512_mul_ps(_mm512_maskz_loadu_ps(mk, x + 16 * p), inv);
        v = _mm512_max_ps(_mm512_min_ps(v, top), _mm512_sub_ps(_mm512_setzero_ps(), top));
        part[p] = _mm512_cvtepi32_epi8(_mm512_cvtps_epi32(v));
    }
    __m256i lo = _mm256_set_m128i(part[1], part[0]), hi = _mm256_set_m128i(part[3], part[2]);
    return _mm512_inserti64x4(_mm512_castsi256_si512(lo), hi, 1);
}

A8_FN static void pack(Amx8Mat *m, const float *W) {
    const size_t in = (size_t)m->in;
    const __m512 top = _mm512_set1_ps(127);
    for (int ob = 0; ob < m->ob; ob++) {
        int8_t *dst = m->tiles + (size_t)ob * (size_t)m->kb * TILE;
        __m512 inv[16];
        for (int j = 0; j < 16; j++) {
            const int o = 16 * ob + j;
            const float s = o < m->out ? largest(W + (size_t)o * in, m->in) / 127 : 0;
            m->scale[o] = s;
            inv[j] = _mm512_set1_ps(s > 0 ? 1 / s : 0);
        }
        for (int k = 0; k < m->kb; k++) {
            __m512i r[16];
            for (int j = 0; j < 16; j++) {
                const int o = 16 * ob + j;
                r[j] = o < m->out ? bytes64(W + (size_t)o * in + 64 * (size_t)k, m->in - 64 * k, inv[j], top)
                                  : _mm512_setzero_si512();
            }
            transpose16(r);
            for (int q = 0; q < 16; q++) _mm512_store_si512((void *)(dst + (size_t)k * TILE + 64 * (size_t)q), r[q]);
        }
    }
}

/* ---- the inputs ---- */

A8_FN static void act_rows(Act8 *a, const float *X, float limit) {
    const __m512 top = _mm512_set1_ps(127);
    const int in = a->in;
    for (int t = 0; t < a->T; t++) {
        const float *x = X + (size_t)t * (size_t)in;
        __m512 mx = _mm512_setzero_ps(), sum = mx;
        for (int i = 0; i < in; i += 16) {
            __mmask16 mk = in - i >= 16 ? (__mmask16)0xffff : (__mmask16)((1u << (in - i)) - 1u);
            __m512 v = _mm512_abs_ps(_mm512_maskz_loadu_ps(mk, x + i));
            mx = _mm512_max_ps(mx, v);
            sum = _mm512_add_ps(sum, v);
        }
        const float most = _mm512_reduce_max_ps(mx), cut = limit * _mm512_reduce_add_ps(sum) / (float)in;
        const float end = most > cut ? cut : most, s = end / 127;
        a->scale[t] = s;
        a->first[t] = (int)a->extra.len;
        if (most > cut) {
            const __m512 e = _mm512_set1_ps(end);
            for (int i = 0; i < in; i += 16) {
                __mmask16 mk = in - i >= 16 ? (__mmask16)0xffff : (__mmask16)((1u << (in - i)) - 1u);
                unsigned over = _mm512_mask_cmp_ps_mask(mk, _mm512_abs_ps(_mm512_maskz_loadu_ps(mk, x + i)), e, _CMP_GT_OQ);
                for (; over; over &= over - 1) {
                    const int j = i + __builtin_ctz(over);
                    vec_push(&a->extra, ((Extra){j, x[j] > 0 ? x[j] - end : x[j] + end}));
                }
            }
        }
        const __m512 inv = _mm512_set1_ps(s > 0 ? 1 / s : 0);
        int8_t *y = a->x + (size_t)t * a->ld;
        for (int i = 0; i < in; i += 64) _mm512_store_si512((void *)(y + i), bytes64(x + i, in - i, inv, top));
    }
    a->first[a->T] = (int)a->extra.len;
}

/* ---- the product ---- */

typedef struct TileCfg {
    uint8_t palette, start;
    uint8_t reserved[14];
    uint16_t colsb[16];
    uint8_t rows[16];
} TileCfg;

/* Tiles 0–3: sums (2 × 2 blocks of 16 × 16 i32), 4–5: X rows, 6–7: W. */
A8_FN static void cfg_load(void) {
    TileCfg c;
    memset(&c, 0, sizeof c);
    c.palette = 1;
    for (int i = 0; i < 8; i++) {
        c.rows[i] = 16;
        c.colsb[i] = 64;
    }
    _tile_loadconfig(&c);
}

/* The sums of rows r0 … r0 + 15 (< T) and output block cb, with what was
 * cut off, the scales and the bias, go to Y. */
A8_FN static void put(const Amx8Mat *m, const Act8 *a, const int32_t *buf, int r0, int cb, const float *b, bool gelu,
                      float *Y) {
    const int c0 = cb * 16, nc = m->out - c0 < 16 ? m->out - c0 : 16;
    const __mmask16 mk = (__mmask16)((1u << nc) - 1u);
    const __m512 bias = _mm512_maskz_loadu_ps(mk, b + c0), sw = _mm512_loadu_ps(m->scale + c0);
    const int8_t *w = m->tiles + (size_t)cb * (size_t)m->kb * TILE;
    for (int i = 0; i < 16 && r0 + i < a->T; i++) {
        const int t = r0 + i;
        __m512 y = _mm512_mul_ps(_mm512_cvtepi32_ps(_mm512_load_si512((const void *)(buf + i * 16))), _mm512_set1_ps(a->scale[t]));
        for (int e = a->first[t]; e < a->first[t + 1]; e++) {
            const Extra x = a->extra.items[e];
            const __m512i line = _mm512_load_si512((const void *)(w + (size_t)(x.j / 64) * TILE + (size_t)(x.j % 64 / 4) * 64));
            const __m512i v = _mm512_srai_epi32(_mm512_sll_epi32(line, _mm_cvtsi32_si128(24 - 8 * (x.j % 4))), 24);
            y = _mm512_fmadd_ps(_mm512_cvtepi32_ps(v), _mm512_set1_ps(x.by), y);
        }
        y = _mm512_fmadd_ps(y, sw, bias);
        if (gelu) y = amx_gelu512(y);
        _mm512_mask_storeu_ps(Y + (size_t)t * (size_t)m->out + (size_t)c0, mk, y);
    }
}

A8_FN static void product(const Amx8Mat *m, const Act8 *a, const float *b, int o0, int o1, bool gelu, float *Y) {
    enum { CHUNK = 4 }; /* row blocks that pass while a pair of output blocks stays in the cache (amx.c) */
    const int nrb = (a->T + 15) / 16, cb0 = o0 / 16, cb1 = (o1 + 15) / 16, kb = m->kb;
    const size_t ld = a->ld;
    _Alignas(64) int32_t buf[4][256];
    cfg_load();
    for (int rc = 0; rc < nrb; rc += CHUNK) {
        const int rend = rc + CHUNK < nrb ? rc + CHUNK : nrb;
        for (int cb = cb0; cb < cb1; cb += 2) {
            const bool two_c = cb + 1 < cb1;
            const int8_t *w0 = m->tiles + (size_t)cb * (size_t)kb * TILE, *w1 = w0 + (size_t)kb * TILE;
            for (int rb = rc; rb < rend; rb += 2) {
                const bool two_r = rb + 1 < rend;
                const int8_t *x0 = a->x + (size_t)rb * 16 * ld, *x1 = x0 + 16 * ld;
                _tile_zero(0);
                _tile_zero(1);
                _tile_zero(2);
                _tile_zero(3);
                for (int k = 0; k < kb; k++) {
                    _tile_loadd(4, x0 + (size_t)k * 64, (long)ld);
                    _tile_loadd(6, w0 + (size_t)k * TILE, 64);
                    _tile_dpbssd(0, 4, 6);
                    if (two_c) {
                        _tile_loadd(7, w1 + (size_t)k * TILE, 64);
                        _tile_dpbssd(1, 4, 7);
                    }
                    if (two_r) {
                        _tile_loadd(5, x1 + (size_t)k * 64, (long)ld);
                        _tile_dpbssd(2, 5, 6);
                        if (two_c) _tile_dpbssd(3, 5, 7);
                    }
                }
                _tile_stored(0, buf[0], 64);
                _tile_stored(1, buf[1], 64);
                _tile_stored(2, buf[2], 64);
                _tile_stored(3, buf[3], 64);
                put(m, a, buf[0], rb * 16, cb, b, gelu, Y);
                if (two_c) put(m, a, buf[1], rb * 16, cb + 1, b, gelu, Y);
                if (two_r) put(m, a, buf[2], (rb + 1) * 16, cb, b, gelu, Y);
                if (two_r && two_c) put(m, a, buf[3], (rb + 1) * 16, cb + 1, b, gelu, Y);
            }
        }
    }
    _tile_release();
}
#else
bool amx8_ready(void) { return false; }
#endif

Amx8Mat *amx8_pack(const float *W, int out, int in) {
    if (!amx8_ready() || out <= 0 || in <= 0) return NULL;
    Amx8Mat *m = xcalloc(1, sizeof *m);
    m->out = out;
    m->in = in;
    m->ob = (out + 15) / 16;
    m->kb = (in + 63) / 64;
    m->tiles = xaligned((size_t)m->ob * (size_t)m->kb * TILE, 0);
    m->scale = xmalloc(sizeof(float) * 16 * (size_t)m->ob);
#ifdef HAVE_AMX
    pack(m, W);
#else
    (void)W;
#endif
    return m;
}

Act8 *amx8_act(const float *X, int T, int in, float limit) {
    Act8 *a = xcalloc(1, sizeof *a);
    a->T = T;
    a->in = in;
    a->ld = (size_t)(in + 63) / 64 * 64;
    const size_t rows = (size_t)(T + 15) / 16 * 16;
    a->x = xaligned(rows * a->ld + 64, 0);
    memset(a->x + (size_t)T * a->ld, 0, (rows - (size_t)T) * a->ld);
    a->scale = xmalloc(sizeof(float) * (size_t)(T + 1));
    a->first = xmalloc(sizeof(int) * (size_t)(T + 1));
#ifdef HAVE_AMX
    act_rows(a, X, limit);
#else
    (void)X, (void)limit;
#endif
    return a;
}

void amx8_linear(const Amx8Mat *m, const Act8 *a, const float *b, int o0, int o1, bool gelu, float *Y) {
#ifdef HAVE_AMX
    if (o0 < o1 && a->T > 0) product(m, a, b, o0, o1, gelu, Y);
#else
    (void)m, (void)a, (void)b, (void)o0, (void)o1, (void)gelu, (void)Y;
#endif
}
