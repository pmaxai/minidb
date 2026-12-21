/* bf16 products on AMX tiles: see amx.h. */
#include "amx.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "util.h"

#if defined(__x86_64__) && defined(__linux__)
#include <immintrin.h>
#include <cpuid.h>
#include <sys/syscall.h>
#include <unistd.h>
#define HAVE_AMX 1
#endif

struct AmxMat {
    int out, in;
    int ob, kb;       /* blocks of 16 outputs and of 32 inputs */
    uint16_t *tiles;  /* tile (o, k) at (o·kb + k)·512: row r, column n holds
                         W[16o + n][32k + 2r], W[16o + n][32k + 2r + 1] */
};

enum { TILE = 512 }; /* bf16 values per tile: 16 rows × 32 */

/* f32 → bf16, rounding to nearest even (finite values; NaN stays NaN). */
static uint16_t bf16(float f) {
    uint32_t u;
    memcpy(&u, &f, sizeof u);
    if ((u & 0x7fffffffu) > 0x7f800000u) return (uint16_t)((u >> 16) | 0x40);
    return (uint16_t)((u + 0x7fffu + ((u >> 16) & 1u)) >> 16);
}

#ifdef HAVE_AMX
#define ARCH_REQ_XCOMP_PERM 0x1023
#define XFEATURE_XTILEDATA 18

/* bf16 products need AVX-512 BF16 (the conversions, and the dot-product
 * kernel without tiles); tiles need AMX and Linux's permission.
 * MINIDB_AMX_NO_TILES=1 uses the AVX-512 kernel (for measurements). */
static int tiles_ok = -1;

/* AMX-TILE and AMX-BF16 (CPUID leaf 7: EDX bits 24 and 22; clang's
 * __builtin_cpu_supports knows no AMX names). */
static bool cpu_has_amx(void) {
    unsigned a, b, c, d;
    if (!__get_cpuid_count(7, 0, &a, &b, &c, &d)) return false;
    return ((d >> 24) & 1) && ((d >> 22) & 1);
}

bool amx_ready(void) {
    static int ready = -1;
    if (ready < 0) {
        ready = __builtin_cpu_supports("avx512bf16") && __builtin_cpu_supports("avx512bw") &&
                __builtin_cpu_supports("avx512vl");
        tiles_ok = ready && cpu_has_amx() &&
                   !getenv("MINIDB_AMX_NO_TILES") && syscall(SYS_arch_prctl, ARCH_REQ_XCOMP_PERM, XFEATURE_XTILEDATA) == 0;
    }
    return ready == 1;
}

bool amx_has_tiles(void) { return amx_ready() && tiles_ok == 1; }
#else
bool amx_ready(void) { return false; }
bool amx_has_tiles(void) { return false; }
#endif

#ifdef HAVE_AMX
static void pack_tiles(AmxMat *m, const float *W);
#endif

AmxMat *amx_pack(const float *W, int out, int in) {
    (void)W;
    if (!amx_ready() || out <= 0 || in <= 0) return NULL;
    AmxMat *m = xcalloc(1, sizeof *m);
    m->out = out;
    m->in = in;
    m->ob = (out + 15) / 16;
    m->kb = (in + 31) / 32;
    m->tiles = xaligned((size_t)m->ob * (size_t)m->kb * TILE * sizeof(uint16_t), 0); /* pack_tiles fills it */
#ifdef HAVE_AMX
    pack_tiles(m, W);
#endif
    return m;
}

void amx_free(AmxMat *m) {
    if (!m) return;
    free(m->tiles);
    free(m);
}

int amx_out(const AmxMat *m) { return m->out; }

#ifdef HAVE_AMX
#define AMX_FN __attribute__((target("amx-tile,amx-bf16,avx512f,avx512bw,avx512vl,avx512bf16")))

AMX_FN static void act_rows(const float *X, int T, int in, int ld, uint16_t *Xb) {
    for (int t = 0; t < T; t++) {
        const float *x = X + (size_t)t * (size_t)in;
        uint16_t *y = Xb + (size_t)t * (size_t)ld;
        int c = 0;
        for (; c + 16 <= in; c += 16) {
            __m256bh h = _mm512_cvtneps_pbh(_mm512_loadu_ps(x + c));
            _mm256_storeu_si256((__m256i *)(void *)(y + c), (__m256i)h);
        }
        for (; c < in; c++) y[c] = bf16(x[c]);
    }
}

typedef struct TileCfg {
    uint8_t palette, start;
    uint8_t reserved[14];
    uint16_t colsb[16];
    uint8_t rows[16];
} TileCfg;

/* Tiles 0–3: sums (2 × 2 blocks of 16 × 16 f32), 4–5: X rows, 6–7: W. */
AMX_FN static void cfg_load(void) {
    TileCfg c;
    memset(&c, 0, sizeof c);
    c.palette = 1;
    for (int i = 0; i < 8; i++) {
        c.rows[i] = 16;
        c.colsb[i] = 64;
    }
    _tile_loadconfig(&c);
}

/* GELU (erf form) for the bf16 path: erf(z) as z·P(z²) (degree-17 odd
 * least-squares fit on |z| ≤ 3.2, z clamped there; tools/fit_gelu.py):
 * |GELU error| ≤ 7e-5, far below the bf16 rounding of the result (2^-9
 * relative). No divide and no exp: about half the operations of the
 * Abramowitz–Stegun form (14% of an embed_docs pass). */
AMX_FN static __m512 gelu512(__m512 x) {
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

/* As put, but GELU(sum + b) rounded to bf16 into Yb (ldyb per row): the
 * next product's input, without an f32 pass between. */
AMX_FN static void put_gelu(const float *buf, int r0, int T, int c0, int nc, const float *b, uint16_t *Yb,
                            size_t ldyb) {
    __mmask16 mk = (__mmask16)((1u << nc) - 1u);
    __m512 bias = b ? _mm512_maskz_loadu_ps(mk, b + c0) : _mm512_setzero_ps();
    for (int i = 0; i < 16 && r0 + i < T; i++) {
        __m256bh h = _mm512_cvtneps_pbh(gelu512(_mm512_add_ps(_mm512_loadu_ps(buf + i * 16), bias)));
        _mm256_mask_storeu_epi16((void *)(Yb + (size_t)(r0 + i) * ldyb + (size_t)c0), mk, (__m256i)h);
    }
}

/* Rows r0 … r0+15 (< T) of a 16 × 16 block of sums go to Y (ldy floats
 * per row) at column c0, nc ≤ 16 columns, plus b (if any). */
AMX_FN static void put(const float *buf, int r0, int T, int c0, int nc, const float *b, float *Y, size_t ldy) {
    __mmask16 mk = (__mmask16)((1u << nc) - 1u);
    __m512 bias = b ? _mm512_maskz_loadu_ps(mk, b + c0) : _mm512_setzero_ps();
    for (int i = 0; i < 16 && r0 + i < T; i++) {
        float *y = Y + (size_t)(r0 + i) * ldy + (size_t)c0;
        _mm512_mask_storeu_ps(y, mk, _mm512_add_ps(_mm512_loadu_ps(buf + i * 16), bias));
    }
}

/* Y[t][o] = b[o] + Xb[t]·W[o] for t < T, o0 ≤ o < o1 (o0 a multiple of
 * 16, columns ≥ out never written): Xb rows ldx bf16 apart (≥ kb·32,
 * padded to 16-row blocks), W as kb-long rows of packed tiles. */
AMX_FN static void mm_tiles(const uint16_t *Xb, size_t ldx, int T, const uint16_t *tiles, int kb, int o0, int o1,
                            int out, const float *b, float *Y, size_t ldy, uint16_t *Yb, size_t ldyb) {
    int nrb = (T + 15) / 16, cb0 = o0 / 16, cb1 = (o1 + 15) / 16;
    float buf[4][256];
    /* rows in chunks of 64 (their bf16 rows stay in L1), inside them a
     * pair of output blocks (kb KB each) stays cached while the chunk's
     * row blocks pass (64-row chunks: 7.0 → 6.1 ms per minilm pass) */
    enum { CHUNK = 4 }; /* row blocks */
    for (int rc = 0; rc < nrb; rc += CHUNK)
    for (int cb = cb0; cb < cb1; cb += 2) {
        bool two_c = cb + 1 < cb1;
        const uint16_t *w0 = tiles + (size_t)cb * (size_t)kb * TILE, *w1 = w0 + (size_t)kb * TILE;
        int rend = rc + CHUNK < nrb ? rc + CHUNK : nrb;
        for (int rb = rc; rb < rend; rb += 2) {
            bool two_r = rb + 1 < rend;
            const uint16_t *x0 = Xb + (size_t)rb * 16 * ldx, *x1 = x0 + 16 * ldx;
            _tile_zero(0);
            _tile_zero(1);
            _tile_zero(2);
            _tile_zero(3);
            for (int k = 0; k < kb; k++) {
                _tile_loadd(4, x0 + (size_t)k * 32, (long)(ldx * 2));
                _tile_loadd(6, w0 + (size_t)k * TILE, 64);
                _tile_dpbf16ps(0, 4, 6);
                if (two_c) {
                    _tile_loadd(7, w1 + (size_t)k * TILE, 64);
                    _tile_dpbf16ps(1, 4, 7);
                }
                if (two_r) {
                    _tile_loadd(5, x1 + (size_t)k * 32, (long)(ldx * 2));
                    _tile_dpbf16ps(2, 5, 6);
                    if (two_c) _tile_dpbf16ps(3, 5, 7);
                }
            }
            _tile_stored(0, buf[0], 64);
            _tile_stored(1, buf[1], 64);
            _tile_stored(2, buf[2], 64);
            _tile_stored(3, buf[3], 64);
            int c0 = cb * 16, c1 = c0 + 16, n0 = out - c0 < 16 ? out - c0 : 16, n1 = out - c1 < 16 ? out - c1 : 16;
            if (Yb) {
                put_gelu(buf[0], rb * 16, T, c0, n0, b, Yb, ldyb);
                if (two_c && n1 > 0) put_gelu(buf[1], rb * 16, T, c1, n1, b, Yb, ldyb);
                if (two_r) put_gelu(buf[2], (rb + 1) * 16, T, c0, n0, b, Yb, ldyb);
                if (two_r && two_c && n1 > 0) put_gelu(buf[3], (rb + 1) * 16, T, c1, n1, b, Yb, ldyb);
                continue;
            }
            put(buf[0], rb * 16, T, c0, n0, b, Y, ldy);
            if (two_c && n1 > 0) put(buf[1], rb * 16, T, c1, n1, b, Y, ldy);
            if (two_r) put(buf[2], (rb + 1) * 16, T, c0, n0, b, Y, ldy);
            if (two_r && two_c && n1 > 0) put(buf[3], (rb + 1) * 16, T, c1, n1, b, Y, ldy);
        }
    }
}

/* Without tiles (AVX-512 BF16): the same product, the same layouts and
 * write-back. A tile's row r of W is 16 outputs × an input pair, so one
 * vdpbf16ps with that pair of x broadcast adds 32 products into 16
 * output lanes; 4 rows × 2 output blocks per step, no horizontal sums. */
#define DP_FN __attribute__((target("avx512f,avx512bw,avx512vl,avx512bf16")))

DP_FN static void mm_dp(const uint16_t *Xb, size_t ldx, int T, const uint16_t *tiles, int kb, int o0, int o1, int out,
                        const float *b, float *Y, size_t ldy, uint16_t *Yb, size_t ldyb) {
    int nrb = (T + 15) / 16, cb0 = o0 / 16, cb1 = (o1 + 15) / 16;
    float buf[2][256];
    for (int cb = cb0; cb < cb1; cb += 2) {
        bool two_c = cb + 1 < cb1;
        const uint16_t *w0 = tiles + (size_t)cb * (size_t)kb * TILE, *w1 = two_c ? w0 + (size_t)kb * TILE : w0;
        for (int rb = 0; rb < nrb; rb++) {
            for (int r4 = 0; r4 < 16; r4 += 4) {
                const uint16_t *x = Xb + (size_t)(rb * 16 + r4) * ldx;
                __m512 a00 = _mm512_setzero_ps(), a01 = a00, a10 = a00, a11 = a00, a20 = a00, a21 = a00, a30 = a00,
                       a31 = a00;
                for (int k = 0; k < kb; k++) {
                    const uint16_t *p0 = w0 + (size_t)k * TILE, *p1 = w1 + (size_t)k * TILE, *xk = x + (size_t)k * 32;
                    for (int r = 0; r < 16; r++) {
                        __m512bh v0 = (__m512bh)_mm512_loadu_si512((const void *)(p0 + r * 32));
                        __m512bh v1 = (__m512bh)_mm512_loadu_si512((const void *)(p1 + r * 32));
                        int32_t q0, q1, q2, q3;
                        memcpy(&q0, xk + 2 * r, 4);
                        memcpy(&q1, xk + ldx + 2 * r, 4);
                        memcpy(&q2, xk + 2 * ldx + 2 * r, 4);
                        memcpy(&q3, xk + 3 * ldx + 2 * r, 4);
                        __m512bh b0 = (__m512bh)_mm512_set1_epi32(q0), b1 = (__m512bh)_mm512_set1_epi32(q1);
                        __m512bh b2 = (__m512bh)_mm512_set1_epi32(q2), b3 = (__m512bh)_mm512_set1_epi32(q3);
                        a00 = _mm512_dpbf16_ps(a00, b0, v0);
                        a01 = _mm512_dpbf16_ps(a01, b0, v1);
                        a10 = _mm512_dpbf16_ps(a10, b1, v0);
                        a11 = _mm512_dpbf16_ps(a11, b1, v1);
                        a20 = _mm512_dpbf16_ps(a20, b2, v0);
                        a21 = _mm512_dpbf16_ps(a21, b2, v1);
                        a30 = _mm512_dpbf16_ps(a30, b3, v0);
                        a31 = _mm512_dpbf16_ps(a31, b3, v1);
                    }
                }
                _mm512_storeu_ps(buf[0] + (r4 + 0) * 16, a00);
                _mm512_storeu_ps(buf[0] + (r4 + 1) * 16, a10);
                _mm512_storeu_ps(buf[0] + (r4 + 2) * 16, a20);
                _mm512_storeu_ps(buf[0] + (r4 + 3) * 16, a30);
                _mm512_storeu_ps(buf[1] + (r4 + 0) * 16, a01);
                _mm512_storeu_ps(buf[1] + (r4 + 1) * 16, a11);
                _mm512_storeu_ps(buf[1] + (r4 + 2) * 16, a21);
                _mm512_storeu_ps(buf[1] + (r4 + 3) * 16, a31);
            }
            int c0 = cb * 16, c1 = c0 + 16, n0 = out - c0 < 16 ? out - c0 : 16, n1 = out - c1 < 16 ? out - c1 : 16;
            if (Yb) {
                put_gelu(buf[0], rb * 16, T, c0, n0, b, Yb, ldyb);
                if (two_c && n1 > 0) put_gelu(buf[1], rb * 16, T, c1, n1, b, Yb, ldyb);
            } else {
                put(buf[0], rb * 16, T, c0, n0, b, Y, ldy);
                if (two_c && n1 > 0) put(buf[1], rb * 16, T, c1, n1, b, Y, ldy);
            }
        }
    }
}

AMX_FN static void linear_tiles(const AmxMat *m, const uint16_t *Xb, int T, const float *b, int o0, int o1,
                                float *Y) {
    cfg_load();
    mm_tiles(Xb, (size_t)m->kb * 32, T, m->tiles, m->kb, o0, o1, m->out, b, Y, (size_t)m->out, NULL, 0);
    _tile_release();
}

/* Per row of a chunk: the best sum seen in each of the 16 lanes (column
 * c·16 + lane) and the column block it came from. */
typedef struct ArgBest {
    __m512 v;
    __m512i cb;
} ArgBest;

/* Folds a 16 × 16 block of sums (columns c0 … c0+nc of block cb, rows
 * r0 … r0+15 < T, local row r0 - base) into the running bests. Strictly
 * greater wins, and blocks come in ascending order: each lane keeps the
 * first column with its maximum. */
AMX_FN static void arg_fold(const float *buf, int r0, int base, int T, int cb, int nc, const float *b,
                            ArgBest *best) {
    __mmask16 mk = (__mmask16)((1u << nc) - 1u);
    __m512 bias = b ? _mm512_maskz_loadu_ps(mk, b + (size_t)cb * 16) : _mm512_setzero_ps();
    __m512i vcb = _mm512_set1_epi32(cb);
    for (int i = 0; i < 16 && r0 + i < T; i++) {
        ArgBest *a = &best[r0 - base + i];
        __m512 v = _mm512_add_ps(_mm512_loadu_ps(buf + i * 16), bias);
        __mmask16 gt = _mm512_mask_cmp_ps_mask(mk, v, a->v, _CMP_GT_OQ);
        a->v = _mm512_mask_mov_ps(a->v, gt, v);
        a->cb = _mm512_mask_mov_epi32(a->cb, gt, vcb);
    }
}

/* The first column with the row's largest sum: the largest lane value,
 * then the smallest column among the lanes holding it. */
AMX_FN static uint32_t arg_pick(const ArgBest *a) {
    float mx = _mm512_reduce_max_ps(a->v);
    __mmask16 at = _mm512_cmp_ps_mask(a->v, _mm512_set1_ps(mx), _CMP_EQ_OQ);
    __m512i col = _mm512_add_epi32(_mm512_slli_epi32(a->cb, 4),
                                   _mm512_set_epi32(15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0));
    if (!at) return 0; /* (NaN sums only) */
    return (uint32_t)_mm512_mask_reduce_min_epi32(at, col);
}

/* mm_tiles' loop with the write-back replaced by arg_fold: no T × out
 * matrix of sums is written and read again (the IVF build's labeling). */
AMX_FN static void argmax_tiles(const AmxMat *m, const uint16_t *Xb, int T, const float *b, uint32_t *idx) {
    size_t ldx = (size_t)m->kb * 32;
    int kb = m->kb, nrb = (T + 15) / 16, ncb = m->ob;
    float buf[4][256];
    enum { CHUNK = 4 }; /* row blocks, as mm_tiles */
    ArgBest best[CHUNK * 16];
    cfg_load();
    for (int rc = 0; rc < nrb; rc += CHUNK) {
        int rend = rc + CHUNK < nrb ? rc + CHUNK : nrb, base = rc * 16;
        for (int i = 0; i < CHUNK * 16; i++) best[i] = (ArgBest){_mm512_set1_ps(-INFINITY), _mm512_setzero_si512()};
        for (int cb = 0; cb < ncb; cb += 2) {
            bool two_c = cb + 1 < ncb;
            const uint16_t *w0 = m->tiles + (size_t)cb * (size_t)kb * TILE, *w1 = w0 + (size_t)kb * TILE;
            for (int rb = rc; rb < rend; rb += 2) {
                bool two_r = rb + 1 < rend;
                const uint16_t *x0 = Xb + (size_t)rb * 16 * ldx, *x1 = x0 + 16 * ldx;
                _tile_zero(0);
                _tile_zero(1);
                _tile_zero(2);
                _tile_zero(3);
                for (int k = 0; k < kb; k++) {
                    _tile_loadd(4, x0 + (size_t)k * 32, (long)(ldx * 2));
                    _tile_loadd(6, w0 + (size_t)k * TILE, 64);
                    _tile_dpbf16ps(0, 4, 6);
                    if (two_c) {
                        _tile_loadd(7, w1 + (size_t)k * TILE, 64);
                        _tile_dpbf16ps(1, 4, 7);
                    }
                    if (two_r) {
                        _tile_loadd(5, x1 + (size_t)k * 32, (long)(ldx * 2));
                        _tile_dpbf16ps(2, 5, 6);
                        if (two_c) _tile_dpbf16ps(3, 5, 7);
                    }
                }
                _tile_stored(0, buf[0], 64);
                _tile_stored(1, buf[1], 64);
                _tile_stored(2, buf[2], 64);
                _tile_stored(3, buf[3], 64);
                int n0 = m->out - cb * 16 < 16 ? m->out - cb * 16 : 16, n1 = m->out - (cb + 1) * 16;
                n1 = n1 < 16 ? n1 : 16;
                arg_fold(buf[0], rb * 16, base, T, cb, n0, b, best);
                if (two_c && n1 > 0) arg_fold(buf[1], rb * 16, base, T, cb + 1, n1, b, best);
                if (two_r) arg_fold(buf[2], (rb + 1) * 16, base, T, cb, n0, b, best);
                if (two_r && two_c && n1 > 0) arg_fold(buf[3], (rb + 1) * 16, base, T, cb + 1, n1, b, best);
            }
        }
        for (int t = base; t < T && t < base + CHUNK * 16; t++) idx[t] = arg_pick(&best[t - base]);
    }
    _tile_release();
}

/* softmax(scale · s[0 … T)) as bf16 into p[0 … Tk), zeros after T. */
/* 2^y for y in [-126, 0] (softmax), relative error ≤ 1.8e-4: a cubic
 * for 2^f, f = y - round(y) in [-0.5, 0.5] (least squares on relative
 * error), then scalef. The probabilities are rounded to bf16 (2^-9). */
AMX_FN static __m512 exp2_soft(__m512 y) {
    y = _mm512_max_ps(y, _mm512_set1_ps(-126.0f));
    __m512 n = _mm512_roundscale_ps(y, _MM_FROUND_TO_NEAREST_INT | _MM_FROUND_NO_EXC);
    __m512 f = _mm512_sub_ps(y, n);
    __m512 p = _mm512_fmadd_ps(_mm512_set1_ps(0.054602792f), f, _mm512_set1_ps(0.24192393f));
    p = _mm512_fmadd_ps(p, f, _mm512_set1_ps(0.69331643f));
    p = _mm512_fmadd_ps(p, f, _mm512_set1_ps(1.0f));
    return _mm512_scalef_ps(p, n);
}

/* softmax(scale · s[0 … T)) as bf16 into p[0 … Tk), zeros after T: the
 * maximum, then e^(scale·(s − max)) as 2^(s·k − max·k) with one FMA (k =
 * scale·log2 e), then the normalized bf16 (s keeps the exponentials). */
AMX_FN static void softmax_row(float *s, int T, float scale, uint16_t *p, int Tk) {
    __m512 mx = _mm512_set1_ps(-INFINITY);
    for (int j = 0; j < T; j += 16) {
        __mmask16 mk = T - j >= 16 ? (__mmask16)0xffff : (__mmask16)((1u << (T - j)) - 1u);
        mx = _mm512_mask_max_ps(mx, mk, mx, _mm512_maskz_loadu_ps(mk, s + j));
    }
    float k = scale * 1.44269504088896341f;
    __m512 vk = _mm512_set1_ps(k), mk_ = _mm512_set1_ps(_mm512_reduce_max_ps(mx) * k), sum = _mm512_setzero_ps();
    for (int j = 0; j < T; j += 16) {
        __mmask16 mk = T - j >= 16 ? (__mmask16)0xffff : (__mmask16)((1u << (T - j)) - 1u);
        __m512 e = _mm512_maskz_mov_ps(mk, exp2_soft(_mm512_fmsub_ps(_mm512_maskz_loadu_ps(mk, s + j), vk, mk_)));
        _mm512_mask_storeu_ps(s + j, mk, e);
        sum = _mm512_add_ps(sum, e);
    }
    __m512 inv = _mm512_set1_ps(1.0f / _mm512_reduce_add_ps(sum));
    for (int j = 0; j < Tk; j += 16) {
        __mmask16 mk = T - j >= 16 ? (__mmask16)0xffff : T > j ? (__mmask16)((1u << (T - j)) - 1u) : 0;
        __m256bh h = _mm512_cvtneps_pbh(_mm512_mul_ps(_mm512_maskz_loadu_ps(mk, s + j), inv));
        _mm256_storeu_si256((__m256i *)(void *)(p + j), (__m256i)h);
    }
}

/* 32 floats from x (n of them valid, the rest zero) as 32 bf16 in order:
 * 16 units of 32 bits holding dims (2r, 2r + 1). */
AMX_FN static __m512i pair32(const float *x, int n) {
    __mmask16 m0 = n >= 16 ? (__mmask16)0xffff : n > 0 ? (__mmask16)((1u << n) - 1u) : 0;
    __mmask16 m1 = n >= 32 ? (__mmask16)0xffff : n > 16 ? (__mmask16)((1u << (n - 16)) - 1u) : 0;
    __m512 lo = _mm512_maskz_loadu_ps(m0, x), hi = _mm512_maskz_loadu_ps(m1, x + 16);
    return (__m512i)_mm512_cvtne2ps_pbh(hi, lo);
}

/* r[k] becomes the k-th column of the 16 × 16 matrix of 32-bit units
 * whose rows were r[0..15] (unpacks, then 128-bit lane shuffles). */
AMX_FN static void transpose16(__m512i r[16]) {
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

/* Row n of W, 32 inputs at a time, goes to column n of its tiles: input
 * pair r to tile row r (16 units of 32 bits, 64 bytes apart). 16 rows'
 * pairs are transposed in registers and every tile byte is written
 * (rows past out and inputs past in as zeros), so the buffer needs no
 * clearing. (Scattering each row's pairs was 3× slower: ~6 ms per
 * thread for minilm, most of the first embed().) */
AMX_FN static void pack_tiles(AmxMat *m, const float *W) {
    for (int ob = 0; ob < m->ob; ob++) {
        uint16_t *dst = m->tiles + (size_t)ob * (size_t)m->kb * TILE;
        for (int c = 0; c < m->kb; c++) {
            __m512i r[16];
            for (int j = 0; j < 16; j++) {
                int n = 16 * ob + j;
                r[j] = n < m->out ? pair32(W + (size_t)n * (size_t)m->in + 32 * (size_t)c, m->in - 32 * c)
                                  : _mm512_setzero_si512();
            }
            transpose16(r);
            for (int k = 0; k < 16; k++) _mm512_store_si512((void *)(dst + (size_t)c * TILE + 32 * (size_t)k), r[k]);
        }
    }
}

AMX_FN static void att_tiles(const float *Q, const float *K, const float *V, int T, int H, int heads, float *ctx) {
    int dh = H / heads, dkb = (dh + 31) / 32, dhp = dkb * 32;
    int Tp = (T + 15) / 16 * 16, Tk = (T + 31) / 32 * 32, tkb = Tk / 32, tob = Tp / 16, vob = dhp / 16;
    uint16_t *Qb = xaligned((size_t)Tp * (size_t)dhp * sizeof(uint16_t), 1);
    uint16_t *Kt = xaligned((size_t)tob * (size_t)dkb * TILE * sizeof(uint16_t), 1); /* "W" = K of the head */
    uint16_t *Vt = xaligned((size_t)vob * (size_t)tkb * TILE * sizeof(uint16_t), 1); /* "W" = its Vᵀ */
    uint16_t *Pb = xaligned((size_t)Tp * (size_t)Tk * sizeof(uint16_t), 1);
    float *S = xaligned(sizeof(float) * (size_t)Tp * (size_t)Tp, 0);
    float scale = 1.0f / sqrtf((float)dh);
    cfg_load();
    for (int h = 0; h < heads; h++) {
        size_t off = (size_t)h * (size_t)dh;
        for (int t = 0; t < T; t++) {
            const float *q = Q + (size_t)t * (size_t)H + off;
            uint16_t *qb = Qb + (size_t)t * (size_t)dhp;
            for (int c = 0; c < dkb; c++) _mm512_storeu_si512((void *)(qb + 32 * c), pair32(q + 32 * c, dh - 32 * c));
        }
        /* token t is output column t of the K tiles (tile t/16, column
         * t%16), pair r of the dims row r: 16 tokens' pairs transposed
         * (a scatter per token was 2/3 of this packing) */
        for (int tb = 0; tb < tob; tb++) {
            for (int c = 0; c < dkb; c++) {
                __m512i r[16];
                for (int j = 0; j < 16; j++) {
                    int t = 16 * tb + j;
                    r[j] = t < T ? pair32(K + (size_t)t * (size_t)H + off + 32 * (size_t)c, dh - 32 * c)
                                 : _mm512_setzero_si512();
                }
                transpose16(r);
                uint16_t *kt = Kt + ((size_t)tb * (size_t)dkb + (size_t)c) * TILE;
                for (int k = 0; k < 16; k++) _mm512_store_si512((void *)(kt + 32 * (size_t)k), r[k]);
            }
        }
        for (int t = 0; t < T; t += 2) { /* tokens t, t+1 are input pair t/2 of the V tiles: one tile row */
            const float *v0 = V + (size_t)t * (size_t)H + off, *v1 = t + 1 < T ? v0 + H : NULL;
            uint16_t *row = Vt + (size_t)(t / 32) * TILE + (size_t)(t % 32 / 2) * 32;
            for (int o = 0; o < vob; o++) {
                int left = dh - 16 * o;
                __mmask16 mk = left >= 16 ? (__mmask16)0xffff : (__mmask16)((1u << left) - 1u);
                __m512 a = _mm512_maskz_loadu_ps(mk, v0 + 16 * o);
                __m512 b = v1 ? _mm512_maskz_loadu_ps(mk, v1 + 16 * o) : _mm512_setzero_ps();
                __m512i both = (__m512i)_mm512_cvtne2ps_pbh(b, a); /* a's 16, then b's 16 */
                __m512i mix = _mm512_permutexvar_epi16(
                    _mm512_set_epi16(31, 15, 30, 14, 29, 13, 28, 12, 27, 11, 26, 10, 25, 9, 24, 8, 23, 7, 22, 6, 21, 5, 20, 4,
                                     19, 3, 18, 2, 17, 1, 16, 0),
                    both);
                _mm512_storeu_si512((void *)(row + (size_t)o * (size_t)tkb * TILE), mix);
            }
        }
        mm_tiles(Qb, (size_t)dhp, T, Kt, dkb, 0, T, T, NULL, S, (size_t)Tp, NULL, 0);
        for (int i = 0; i < T; i++) softmax_row(S + (size_t)i * (size_t)Tp, T, scale, Pb + (size_t)i * (size_t)Tk, Tk);
        mm_tiles(Pb, (size_t)Tk, T, Vt, tkb, 0, dh, dh, NULL, ctx + off, (size_t)H, NULL, 0);
    }
    _tile_release();
    free(Qb);
    free(Kt);
    free(Vt);
    free(Pb);
    free(S);
}
#endif

uint16_t *amx_act(const AmxMat *m, const float *X, int T) {
    size_t ld = (size_t)m->kb * 32, rows = (size_t)(T + 15) / 16 * 16;
    uint16_t *Xb = xaligned((rows * ld + 1) * sizeof(uint16_t), 1);
#ifdef HAVE_AMX
    act_rows(X, T, m->in, (int)ld, Xb);
#else
    for (int t = 0; t < T; t++) {
        for (int c = 0; c < m->in; c++) Xb[(size_t)t * ld + (size_t)c] = bf16(X[(size_t)t * (size_t)m->in + (size_t)c]);
    }
#endif
    return Xb;
}

void amx_attention(const float *Q, const float *K, const float *V, int T, int H, int heads, float *ctx) {
#ifdef HAVE_AMX
    if (T > 0) att_tiles(Q, K, V, T, H, heads, ctx);
#else
    (void)Q, (void)K, (void)V, (void)T, (void)H, (void)heads, (void)ctx;
#endif
}

uint16_t *amx_act_zero(const AmxMat *m, int T) {
    size_t ld = (size_t)m->kb * 32, rows = (size_t)(T + 15) / 16 * 16;
    return xaligned((rows * ld + 1) * sizeof(uint16_t), 1);
}

#ifdef HAVE_AMX
AMX_FN static void gelu_tiles(const AmxMat *m, const uint16_t *Xb, int T, const float *b, int o0, int o1,
                              const AmxMat *next, uint16_t *Yb) {
    cfg_load();
    mm_tiles(Xb, (size_t)m->kb * 32, T, m->tiles, m->kb, o0, o1, m->out, b, NULL, 0, Yb, (size_t)next->kb * 32);
    _tile_release();
}
#endif

void amx_linear_gelu(const AmxMat *m, const uint16_t *Xb, int T, const float *b, int o0, int o1, const AmxMat *next,
                     uint16_t *Yb) {
#ifdef HAVE_AMX
    if (o0 >= o1 || T <= 0) return;
    if (!amx_has_tiles()) {
        mm_dp(Xb, (size_t)m->kb * 32, T, m->tiles, m->kb, o0, o1, m->out, b, NULL, 0, Yb, (size_t)next->kb * 32);
        return;
    }
    gelu_tiles(m, Xb, T, b, o0, o1, next, Yb);
#else
    (void)m, (void)Xb, (void)T, (void)b, (void)o0, (void)o1, (void)next, (void)Yb;
#endif
}

void amx_argmax(const AmxMat *m, const uint16_t *Xb, int T, const float *b, uint32_t *idx) {
    if (T <= 0) return;
#ifdef HAVE_AMX
    if (amx_has_tiles()) {
        argmax_tiles(m, Xb, T, b, idx);
        return;
    }
#endif
    float *Y = xmalloc(sizeof(float) * (size_t)T * (size_t)m->out);
    amx_linear(m, Xb, T, b, 0, m->out, Y);
    for (int t = 0; t < T; t++) {
        const float *y = Y + (size_t)t * (size_t)m->out;
        uint32_t best = 0;
        for (int o = 1; o < m->out; o++) {
            if (y[o] > y[best]) best = (uint32_t)o;
        }
        idx[t] = best;
    }
    free(Y);
}

void amx_linear(const AmxMat *m, const uint16_t *Xb, int T, const float *b, int o0, int o1, float *Y) {
#ifdef HAVE_AMX
    if (o0 >= o1 || T <= 0) return;
    if (!amx_has_tiles()) {
        mm_dp(Xb, (size_t)m->kb * 32, T, m->tiles, m->kb, o0, o1, m->out, b, Y, (size_t)m->out, NULL, 0);
        return;
    }
    linear_tiles(m, Xb, T, b, o0, o1, Y);
#else
    (void)m, (void)Xb, (void)T, (void)b, (void)o0, (void)o1, (void)Y;
#endif
}
