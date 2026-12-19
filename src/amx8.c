/* int8 products on AMX tiles: see amx8.h. */
#include "amx8.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "amx.h"
#include "util.h"

#if defined(__x86_64__) && defined(__linux__)
#include <immintrin.h>
#define HAVE_AMX8 1
#endif

struct Amx8Mat {
    int out, in;
    int ob, kb;      /* blocks of 16 outputs and of 64 inputs */
    int8_t *tiles;   /* tile (o, k) at (o·kb + k)·1024: row r, column n holds
                        W8[16o + n][64k + 4r … 64k + 4r + 3] */
    float *ws;       /* per output: the weight scale */
};

struct Amx8Act {
    int T, ld;       /* rows used; bytes per row (kb·64) */
    int8_t *q;       /* rows padded to 16 */
    float *s;        /* per row: the scale */
};

enum { TILE8 = 1024 }; /* bytes per tile: 16 rows × 64 */

bool amx8_ready(void) {
#ifdef HAVE_AMX8
    static int ready = -1;
    if (ready < 0) ready = amx_ready() && __builtin_cpu_supports("amx-int8");
    return ready == 1;
#else
    return false;
#endif
}

/* n floats (the rest of a 64-block zero) as int8 with scale s. */
static void quant(const float *x, int n, float inv, int8_t *q) {
    for (int i = 0; i < n; i++) {
        long v = lrintf(x[i] * inv);
        q[i] = (int8_t)(v > 127 ? 127 : v < -127 ? -127 : v);
    }
}

static float row_scale(const float *x, int n) {
    float mx = 0;
    for (int i = 0; i < n; i++) {
        float a = fabsf(x[i]);
        mx = a > mx ? a : mx;
    }
    return mx > 0 && isfinite(mx) ? mx / 127.0f : 1.0f;
}

Amx8Mat *amx8_pack(const float *W, int out, int in) {
    if (!amx8_ready() || out <= 0 || in <= 0) return NULL;
    Amx8Mat *m = xcalloc(1, sizeof *m);
    m->out = out;
    m->in = in;
    m->ob = (out + 15) / 16;
    m->kb = (in + 63) / 64;
    m->tiles = xcalloc((size_t)m->ob * (size_t)m->kb * TILE8, 1);
    m->ws = xmalloc(sizeof(float) * (size_t)(out + 1));
    int8_t *row = xmalloc((size_t)m->kb * 64);
    for (int n = 0; n < out; n++) {
        const float *w = W + (size_t)n * (size_t)in;
        float s = row_scale(w, in);
        m->ws[n] = s;
        memset(row, 0, (size_t)m->kb * 64);
        quant(w, in, 1.0f / s, row);
        int8_t *col = m->tiles + (size_t)(n / 16) * (size_t)m->kb * TILE8 + (size_t)(n % 16) * 4;
        for (int k = 0; k < m->kb; k++) {
            for (int r = 0; r < 16; r++) memcpy(col + (size_t)k * TILE8 + (size_t)r * 64, row + 64 * k + 4 * r, 4);
        }
    }
    free(row);
    return m;
}

void amx8_free(Amx8Mat *m) {
    if (!m) return;
    free(m->tiles);
    free(m->ws);
    free(m);
}

#ifdef HAVE_AMX8
/* A row's scale and codes with AVX-512 (round to nearest even). */
__attribute__((target("avx512f,avx512bw"))) static float quant_row(const float *x, int n, int8_t *q) {
    __m512 mx = _mm512_setzero_ps();
    int i = 0;
    for (; i + 16 <= n; i += 16) mx = _mm512_max_ps(mx, _mm512_abs_ps(_mm512_loadu_ps(x + i)));
    float m = _mm512_reduce_max_ps(mx);
    for (int j = i; j < n; j++) m = fabsf(x[j]) > m ? fabsf(x[j]) : m;
    float s = m > 0 && isfinite(m) ? m / 127.0f : 1.0f, inv = 1.0f / s;
    __m512 vi = _mm512_set1_ps(inv);
    for (i = 0; i + 16 <= n; i += 16) {
        __m512i v = _mm512_cvtps_epi32(_mm512_mul_ps(_mm512_loadu_ps(x + i), vi));
        _mm_storeu_si128((__m128i *)(void *)(q + i), _mm512_cvtsepi32_epi8(v));
    }
    quant(x + i, n - i, inv, q + i);
    return s;
}
#endif

Amx8Act *amx8_act(const Amx8Mat *m, const float *X, int T) {
    Amx8Act *a = xcalloc(1, sizeof *a);
    size_t rows = (size_t)(T + 15) / 16 * 16;
    a->T = T;
    a->ld = m->kb * 64;
    a->q = xcalloc(rows * (size_t)a->ld + 1, 1);
    a->s = xmalloc(sizeof(float) * (rows + 1));
    for (int t = 0; t < T; t++) {
        const float *x = X + (size_t)t * (size_t)m->in;
        int8_t *q = a->q + (size_t)t * (size_t)a->ld;
#ifdef HAVE_AMX8
        a->s[t] = quant_row(x, m->in, q);
#else
        a->s[t] = row_scale(x, m->in);
        quant(x, m->in, 1.0f / a->s[t], q);
#endif
    }
    return a;
}

void amx8_act_free(Amx8Act *a) {
    if (!a) return;
    free(a->q);
    free(a->s);
    free(a);
}

#ifdef HAVE_AMX8
#define AMX8_FN __attribute__((target("amx-tile,amx-int8,avx512f,avx512bw,avx512vl")))

typedef struct TileCfg8 {
    uint8_t palette, start;
    uint8_t reserved[14];
    uint16_t colsb[16];
    uint8_t rows[16];
} TileCfg8;

AMX8_FN static void cfg_load8(void) {
    TileCfg8 c;
    memset(&c, 0, sizeof c);
    c.palette = 1;
    for (int i = 0; i < 8; i++) {
        c.rows[i] = 16;
        c.colsb[i] = 64;
    }
    _tile_loadconfig(&c);
}

/* Y rows r0 … (< T), columns c0 … c0 + nc: sum · sx[row] · ws[col] + b. */
AMX8_FN static void put8(const int32_t *buf, const float *sx, int r0, int T, const float *ws, int c0, int nc,
                         const float *b, float *Y, size_t ldy) {
    __mmask16 mk = (__mmask16)((1u << nc) - 1u);
    __m512 bias = b ? _mm512_maskz_loadu_ps(mk, b + c0) : _mm512_setzero_ps();
    __m512 w = _mm512_maskz_loadu_ps(mk, ws + c0);
    for (int i = 0; i < 16 && r0 + i < T; i++) {
        __m512 v = _mm512_cvtepi32_ps(_mm512_loadu_si512((const void *)(buf + i * 16)));
        __m512 sc = _mm512_mul_ps(w, _mm512_set1_ps(sx[r0 + i]));
        _mm512_mask_storeu_ps(Y + (size_t)(r0 + i) * ldy + (size_t)c0, mk, _mm512_fmadd_ps(v, sc, bias));
    }
}

AMX8_FN static void linear8(const Amx8Mat *m, const Amx8Act *a, const float *b, int o0, int o1, float *Y) {
    cfg_load8();
    int T = a->T, nrb = (T + 15) / 16, kb = m->kb, cb0 = o0 / 16, cb1 = (o1 + 15) / 16, out = m->out;
    size_t ldx = (size_t)a->ld;
    int32_t buf[4][256];
    for (int cb = cb0; cb < cb1; cb += 2) {
        bool two_c = cb + 1 < cb1;
        const int8_t *w0 = m->tiles + (size_t)cb * (size_t)kb * TILE8, *w1 = w0 + (size_t)kb * TILE8;
        for (int rb = 0; rb < nrb; rb += 2) {
            bool two_r = rb + 1 < nrb;
            const int8_t *x0 = a->q + (size_t)rb * 16 * ldx, *x1 = x0 + 16 * ldx;
            _tile_zero(0);
            _tile_zero(1);
            _tile_zero(2);
            _tile_zero(3);
            for (int k = 0; k < kb; k++) {
                _tile_loadd(4, x0 + (size_t)k * 64, (long)ldx);
                _tile_loadd(6, w0 + (size_t)k * TILE8, 64);
                _tile_dpbssd(0, 4, 6);
                if (two_c) {
                    _tile_loadd(7, w1 + (size_t)k * TILE8, 64);
                    _tile_dpbssd(1, 4, 7);
                }
                if (two_r) {
                    _tile_loadd(5, x1 + (size_t)k * 64, (long)ldx);
                    _tile_dpbssd(2, 5, 6);
                    if (two_c) _tile_dpbssd(3, 5, 7);
                }
            }
            _tile_stored(0, buf[0], 64);
            _tile_stored(1, buf[1], 64);
            _tile_stored(2, buf[2], 64);
            _tile_stored(3, buf[3], 64);
            int c0 = cb * 16, c1 = c0 + 16, n0 = out - c0 < 16 ? out - c0 : 16, n1 = out - c1 < 16 ? out - c1 : 16;
            put8(buf[0], a->s, rb * 16, T, m->ws, c0, n0, b, Y, (size_t)out);
            if (two_c && n1 > 0) put8(buf[1], a->s, rb * 16, T, m->ws, c1, n1, b, Y, (size_t)out);
            if (two_r) put8(buf[2], a->s, (rb + 1) * 16, T, m->ws, c0, n0, b, Y, (size_t)out);
            if (two_r && two_c && n1 > 0) put8(buf[3], a->s, (rb + 1) * 16, T, m->ws, c1, n1, b, Y, (size_t)out);
        }
    }
    _tile_release();
}
#endif

void amx8_linear(const Amx8Mat *m, const Amx8Act *a, const float *b, int o0, int o1, float *Y) {
#ifdef HAVE_AMX8
    if (o0 < o1 && a->T > 0) linear8(m, a, b, o0, o1, Y);
#else
    (void)m, (void)a, (void)b, (void)o0, (void)o1, (void)Y;
#endif
}
