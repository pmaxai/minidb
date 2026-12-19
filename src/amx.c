/* bf16 products on AMX tiles: see amx.h. */
#include "amx.h"

#include <stdlib.h>
#include <string.h>

#include "util.h"

#if defined(__x86_64__) && defined(__linux__)
#include <immintrin.h>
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

bool amx_ready(void) {
    static int ready = -1;
    if (ready < 0) {
        ready = __builtin_cpu_supports("amx-tile") && __builtin_cpu_supports("amx-bf16") &&
                __builtin_cpu_supports("avx512bf16") && __builtin_cpu_supports("avx512bw") &&
                syscall(SYS_arch_prctl, ARCH_REQ_XCOMP_PERM, XFEATURE_XTILEDATA) == 0;
    }
    return ready == 1;
}
#else
bool amx_ready(void) { return false; }
#endif

AmxMat *amx_pack(const float *W, int out, int in) {
    if (!amx_ready() || out <= 0 || in <= 0) return NULL;
    AmxMat *m = xcalloc(1, sizeof *m);
    m->out = out;
    m->in = in;
    m->ob = (out + 15) / 16;
    m->kb = (in + 31) / 32;
    m->tiles = xcalloc((size_t)m->ob * (size_t)m->kb * TILE, sizeof(uint16_t));
    for (int o = 0; o < m->ob; o++) {
        for (int k = 0; k < m->kb; k++) {
            uint16_t *t = m->tiles + ((size_t)o * (size_t)m->kb + (size_t)k) * TILE;
            for (int n = 0; n < 16 && 16 * o + n < out; n++) {
                const float *w = W + (size_t)(16 * o + n) * (size_t)in;
                for (int r = 0; r < 16; r++) {
                    for (int j = 0; j < 2; j++) {
                        int c = 32 * k + 2 * r + j;
                        if (c < in) t[r * 32 + n * 2 + j] = bf16(w[c]);
                    }
                }
            }
        }
    }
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

/* Sums of the 16-row block of tile (i) go to Y rows r0 … (bias added). */
static void put(const float *buf, int r0, int T, int c0, int out, const float *b, float *Y) {
    int nc = out - c0 < 16 ? out - c0 : 16;
    for (int i = 0; i < 16 && r0 + i < T; i++) {
        float *y = Y + (size_t)(r0 + i) * (size_t)out + (size_t)c0;
        for (int n = 0; n < nc; n++) y[n] = buf[i * 16 + n] + b[c0 + n];
    }
}

AMX_FN static void linear_tiles(const AmxMat *m, const uint16_t *Xb, int T, const float *b, int o0, int o1,
                                float *Y) {
    cfg_load();
    int nrb = (T + 15) / 16, kb = m->kb, cb0 = o0 / 16, cb1 = (o1 + 15) / 16;
    size_t ldx = (size_t)kb * 32; /* bf16 per X row */
    float buf[4][256];
    for (int rb = 0; rb < nrb; rb += 2) {
        bool two_r = rb + 1 < nrb;
        const uint16_t *x0 = Xb + (size_t)rb * 16 * ldx, *x1 = x0 + 16 * ldx;
        for (int cb = cb0; cb < cb1; cb += 2) {
            bool two_c = cb + 1 < cb1;
            const uint16_t *w0 = m->tiles + (size_t)cb * (size_t)kb * TILE, *w1 = w0 + (size_t)kb * TILE;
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
            put(buf[0], rb * 16, T, cb * 16, m->out, b, Y);
            if (two_c) put(buf[1], rb * 16, T, (cb + 1) * 16, m->out, b, Y);
            if (two_r) put(buf[2], (rb + 1) * 16, T, cb * 16, m->out, b, Y);
            if (two_r && two_c) put(buf[3], (rb + 1) * 16, T, (cb + 1) * 16, m->out, b, Y);
        }
    }
    _tile_release();
}
#endif

uint16_t *amx_act(const AmxMat *m, const float *X, int T) {
    size_t ld = (size_t)m->kb * 32, rows = (size_t)(T + 15) / 16 * 16;
    uint16_t *Xb = xcalloc(rows * ld + 1, sizeof(uint16_t));
#ifdef HAVE_AMX
    act_rows(X, T, m->in, (int)ld, Xb);
#else
    for (int t = 0; t < T; t++) {
        for (int c = 0; c < m->in; c++) Xb[(size_t)t * ld + (size_t)c] = bf16(X[(size_t)t * (size_t)m->in + (size_t)c]);
    }
#endif
    return Xb;
}

void amx_linear(const AmxMat *m, const uint16_t *Xb, int T, const float *b, int o0, int o1, float *Y) {
#ifdef HAVE_AMX
    if (o0 < o1 && T > 0) linear_tiles(m, Xb, T, b, o0, o1, Y);
#else
    (void)m, (void)Xb, (void)T, (void)b, (void)o0, (void)o1, (void)Y;
#endif
}
