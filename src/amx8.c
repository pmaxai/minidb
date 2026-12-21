/* 8-bit products on AMX tiles: see amx8.h. */
#include "amx8.h"

#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#include "amx.h"
#include "util.h"

#if defined(__x86_64__) && defined(__linux__)
#include <cpuid.h>
#include <immintrin.h>
#include "amx_simd.h"
#define HAVE_AMX 1
#endif

struct Amx8Mat {
    int out, in;
    int ob, kb;     /* blocks of 16 outputs and of 64 inputs */
    int8_t *tiles;  /* tile (o, k) at (o·kb + k)·1024: row r, byte 4n + i holds W[16o + n][64k + 4r + i] */
    float *scale;   /* per output (padded to 16): W = number · scale */
    float *sum;     /* per output: its numbers' sum · scale */
};

/* What number j of row t was cut off by, in units of the row's scale. */
typedef struct Extra {
    int t, j, by;
} Extra;

/* Inputs cut off in many rows (`HOT` of them at most) are multiplied for
 * every row, as pairs; the others from a list per row. */
enum { TILE = 1024, HOT = 4 };

struct Act8 {
    int T, in;
    bool gelu;    /* 0 … 255 for −GELU_LOW … GELU_CUT, else −128 … 127 */
    size_t ld;    /* bytes per row, a multiple of 64 */
    uint8_t *x;   /* rows up to a multiple of 16, zero padded */
    float *scale; /* per row (gelu: all the same) */
    VEC(Extra) found;     /* in any order */
    pthread_mutex_t mu;   /* found, while products write */
    Extra *extra;         /* row t's are extra[first[t]] … (without the hot ones) */
    size_t cap;
    int *first;           /* T + 1 */
    int nhot, hot[HOT];
    int16_t *hotby;       /* HOT per row */
    int *count;           /* per input, zeros between uses */
};

/* The larger inputs are cut off at so many times the mean size of their
 * row, GELU'd ones at a fixed size (its scale is built into GELU: it is
 * the inputs around 0 that it bends). Measured on 58 texts with the
 * bundled models: about one number per row is cut off, and the vectors'
 * cosines to those in f32 are the same as with exact inputs of the second
 * feed-forward product (EXPERIMENTS.md). */
static const float CUT = 8, GELU_CUT = 3, GELU_LOW = 0.17f;

void amx8_free(Amx8Mat *m) {
    if (!m) return;
    free(m->tiles);
    free(m->scale);
    free(m->sum);
    free(m);
}

void act8_free(Act8 *a) {
    if (!a) return;
    free(a->x);
    free(a->scale);
    vec_free(&a->found);
    pthread_mutex_destroy(&a->mu);
    free(a->extra);
    free(a->first);
    free(a->hotby);
    free(a->count);
    free(a);
}

#ifdef HAVE_AMX
/* Φ (the normal distribution's) as a line in each of 31 pieces of a
 * quarter around 0, 0 below and 1 above: |error| < 1e-3, a tenth of a
 * step of the 8 bits GELU(x) = x·Φ(x) goes into. */
static _Alignas(64) float phi_at0[32], phi_slope[32];

static void phi_init(void) {
    for (int i = 0; i < 32; i++) {
        const double c = (i - 16) / 4.0, h = 0.125, d = exp(-c * c / 2) * 0.3989422804014327;
        phi_slope[i] = i <= 1 || i == 31 ? 0 : (float)d;
        phi_at0[i] = i <= 1 ? 0 : i == 31 ? 1 : (float)(0.5 * erfc(-c / 1.4142135623730951) - d * c - c * d * h * h / 4);
    }
}

#endif

Act8 *act8_make(int T, int in, bool gelu) {
    Act8 *a = xcalloc(1, sizeof *a);
    a->in = in;
    a->gelu = gelu;
    a->ld = (size_t)(in + 63) / 64 * 64;
    a->x = xaligned(((size_t)T + 15) / 16 * 16 * a->ld + 64, 0);
    a->scale = xmalloc(sizeof(float) * (size_t)(T + 1));
    a->first = xmalloc(sizeof(int) * (size_t)(T + 1));
    a->hotby = xmalloc(sizeof(int16_t) * HOT * (size_t)(T + 1));
    a->count = xcalloc((size_t)in, sizeof(int));
    pthread_mutex_init(&a->mu, NULL);
#ifdef HAVE_AMX
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    if (gelu) pthread_once(&once, phi_init);
#endif
    return a;
}

/* T rows are coming. */
void act8_begin(Act8 *a, int rows) {
    a->T = rows;
    a->found.len = 0;
    const size_t all = ((size_t)rows + 15) / 16 * 16;
    memset(a->x + (size_t)rows * a->ld, 0, (all - (size_t)rows) * a->ld);
    if (a->gelu) {
        for (int t = 0; t < rows; t++) {
            a->scale[t] = (GELU_CUT + GELU_LOW) / 255;
            /* the last line of a row: outputs that fill it only in part */
            memset(a->x + (size_t)t * a->ld + a->ld - 64, 0, 64);
        }
    }
}

/* 16-bit products take 16-bit numbers: a larger one is several. */
static void found_add(Act8 *a, int t, int j, int by) {
    enum { MOST = 32767 };
    for (; by > MOST; by -= MOST) vec_push(&a->found, ((Extra){t, j, MOST}));
    for (; by < -MOST; by += MOST) vec_push(&a->found, ((Extra){t, j, -MOST}));
    vec_push(&a->found, ((Extra){t, j, by}));
}

/* What was cut off, ready for the products: the inputs cut off in an
 * eighth of the rows or more per row, the others in lists. */
void act8_end(Act8 *a) {
    const int T = a->T;
    const size_t n = a->found.len;
    const Extra *f = a->found.items;
    a->nhot = 0;
    memset(a->first, 0, sizeof(int) * (size_t)(T + 1));
    if (!n) return;
    if (n > a->cap) {
        a->cap = 2 * n;
        a->extra = xrealloc(a->extra, a->cap * sizeof *a->extra);
    }
    for (size_t i = 0; i < n; i++) a->count[f[i].j]++;
    for (size_t i = 0; i < n && a->nhot < HOT; i++) {
        int *c = &a->count[f[i].j];
        if (*c >= 2 && *c * 8 >= T) { /* −k: hot, number k − 1 */
            a->hot[a->nhot++] = f[i].j;
            *c = -a->nhot;
        }
    }
    if (a->nhot) memset(a->hotby, 0, sizeof(int16_t) * HOT * (size_t)T);
    for (size_t i = 0; i < n; i++) {
        const int c = a->count[f[i].j];
        int16_t *h = c < 0 ? &a->hotby[(size_t)f[i].t * HOT + (size_t)(-c - 1)] : NULL;
        if (!h || *h) a->first[f[i].t + 1]++; /* (a number in several parts: one hot) */
        else *h = (int16_t)f[i].by;
    }
    for (int t = 0; t < T; t++) a->first[t + 1] += a->first[t];
    if (a->nhot) memset(a->hotby, 0, sizeof(int16_t) * HOT * (size_t)T);
    for (size_t i = 0; i < n; i++) {
        const int c = a->count[f[i].j];
        int16_t *h = c < 0 ? &a->hotby[(size_t)f[i].t * HOT + (size_t)(-c - 1)] : NULL;
        if (!h || *h) a->extra[a->first[f[i].t]++] = f[i];
        else *h = (int16_t)f[i].by;
    }
    for (int t = T; t > 0; t--) a->first[t] = a->first[t - 1];
    a->first[0] = 0;
    for (size_t i = 0; i < n; i++) a->count[f[i].j] = 0;
}

#ifdef HAVE_AMX
#define A8_FN __attribute__((target("amx-tile,amx-int8,avx512f,avx512bw,avx512vl,avx512dq,avx512vnni")))

bool amx8_ready(void) {
    unsigned a, b, c, d;
    if (!amx_has_tiles() || !__get_cpuid_count(7, 0, &a, &b, &c, &d)) return false;
    return ((d >> 25) & 1) && ((c >> 11) & 1); /* AMX-INT8, AVX512_VNNI */
}

/* ---- the weights ---- */

A8_FN static inline __mmask16 first16(int n) { return n >= 16 ? (__mmask16)0xffff : n > 0 ? (__mmask16)((1u << n) - 1u) : 0; }

A8_FN static float largest(const float *x, int n) {
    __m512 m = _mm512_setzero_ps();
    for (int i = 0; i < n; i += 16) m = _mm512_max_ps(m, _mm512_abs_ps(_mm512_maskz_loadu_ps(first16(n - i), x + i)));
    return _mm512_reduce_max_ps(m);
}

/* 64 floats at x (n of them there) times inv, rounded, as bytes (−128 …
 * 127: larger ones are cut off). */
A8_FN static inline __m512i bytes64(const float *x, int n, __m512 inv) {
    __m512i p[4];
    for (int i = 0; i < 4; i++) {
        const __m512 v = n >= 64 ? _mm512_loadu_ps(x + 16 * i) : _mm512_maskz_loadu_ps(first16(n - 16 * i), x + 16 * i);
        p[i] = _mm512_cvtps_epi32(_mm512_mul_ps(v, inv));
    }
    const __m512i b = _mm512_packs_epi16(_mm512_packs_epi32(p[0], p[1]), _mm512_packs_epi32(p[2], p[3]));
    return _mm512_permutexvar_epi32(_mm512_setr_epi32(0, 4, 8, 12, 1, 5, 9, 13, 2, 6, 10, 14, 3, 7, 11, 15), b);
}

A8_FN static void pack(Amx8Mat *m, const float *W) {
    const size_t in = (size_t)m->in;
    for (int ob = 0; ob < m->ob; ob++) {
        int8_t *dst = m->tiles + (size_t)ob * (size_t)m->kb * TILE;
        __m512 inv[16];
        for (int j = 0; j < 16; j++) {
            const int o = 16 * ob + j;
            const float s = o < m->out ? largest(W + (size_t)o * in, m->in) / 127 : 0;
            m->scale[o] = s;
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
        _mm512_storeu_ps(m->sum + 16 * ob, _mm512_mul_ps(_mm512_cvtepi32_ps(sum), _mm512_loadu_ps(m->scale + 16 * ob)));
    }
}

/* ---- the inputs ---- */

A8_FN static void act_rows(Act8 *a, const float *X) {
    const int in = a->in;
    for (int t = 0; t < a->T; t++) {
        const float *x = X + (size_t)t * (size_t)in;
        __m512 mx = _mm512_setzero_ps(), sum = mx;
        for (int i = 0; i < in; i += 16) {
            const __m512 v = _mm512_abs_ps(in - i >= 16 ? _mm512_loadu_ps(x + i) : _mm512_maskz_loadu_ps(first16(in - i), x + i));
            mx = _mm512_max_ps(mx, v);
            sum = _mm512_add_ps(sum, v);
        }
        const float most = _mm512_reduce_max_ps(mx), cut = CUT * _mm512_reduce_add_ps(sum) / (float)in;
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
                for (; over; over &= over - 1) found_add(a, t, i + __builtin_ctz(over), b[__builtin_ctz(over)]);
            }
        }
        uint8_t *y = a->x + (size_t)t * a->ld;
        for (int i = 0; i < in; i += 64) _mm512_store_si512((void *)(y + i), bytes64(x + i, in - i, inv));
    }
}

/* ---- the product ---- */

/* The weights of input j for the 16 outputs whose tiles start at w. */
A8_FN static inline __m512i weights_of(const int8_t *w, int j) {
    const __m512i line = _mm512_load_si512((const void *)(w + (size_t)(j / 64) * TILE + (size_t)(j % 64 / 4) * 64));
    return _mm512_srai_epi32(_mm512_sll_epi32(line, _mm_cvtsi32_si128(24 - 8 * (j % 4))), 24);
}

A8_FN static inline __m512 gelu(__m512 x, __m512 a0, __m512 a1, __m512 b0, __m512 b1) {
    const __m512 near = _mm512_range_ps(x, _mm512_set1_ps(3.87f), 2); /* the smaller size with x's sign */
    /* the nearest quarter in the low bits (which are all vpermi2ps reads) */
    const __m512i i = _mm512_castps_si512(_mm512_fmadd_ps(near, _mm512_set1_ps(4), _mm512_set1_ps(12582912 + 16)));
    const __m512 at0 = _mm512_permutex2var_ps(a0, i, a1), slope = _mm512_permutex2var_ps(b0, i, b1);
    return _mm512_mul_ps(x, _mm512_fmadd_ps(near, slope, at0));
}

/* Where a product's results go: floats, or GELU'd bytes of next (and
 * what was cut off). */
typedef struct Out {
    float *Y;
    Act8 *next;
    VEC(Extra) found;
} Out;

/* The sums of rows r0 … r0 + 15 (< T) and output block cb, with what was
 * cut off, the scales and the bias, go to o. */
A8_FN static void put(const Amx8Mat *m, const Act8 *a, const int32_t *buf, int r0, int cb, const float *b, Out *o) {
    const int c0 = cb * 16;
    const __mmask16 mk = first16(m->out - c0);
    const __m512 sw = _mm512_loadu_ps(m->scale + c0);
    __m512 bias = _mm512_maskz_loadu_ps(mk, b + c0);
    if (a->gelu) bias = _mm512_fnmadd_ps(_mm512_loadu_ps(m->sum + c0), _mm512_set1_ps(GELU_LOW), bias);
    const int8_t *w = m->tiles + (size_t)cb * (size_t)m->kb * TILE;
    const int pairs = (a->nhot + 1) / 2;
    __m512i hot[HOT / 2];
    for (int p = 0; p < pairs; p++) {
        const __m512i w0 = weights_of(w, a->hot[2 * p]);
        const __m512i w1 = 2 * p + 1 < a->nhot ? weights_of(w, a->hot[2 * p + 1]) : _mm512_setzero_si512();
        hot[p] = _mm512_mask_blend_epi16(0xAAAAAAAAu, w0, _mm512_slli_epi32(w1, 16));
    }
    const __m512 a0 = _mm512_load_ps(phi_at0), a1 = _mm512_load_ps(phi_at0 + 16);
    const __m512 s0 = _mm512_load_ps(phi_slope), s1 = _mm512_load_ps(phi_slope + 16);
    const __m512 inv = _mm512_set1_ps(255 / (GELU_CUT + GELU_LOW)), low = _mm512_set1_ps(GELU_LOW * 255 / (GELU_CUT + GELU_LOW));
    for (int i = 0; i < 16 && r0 + i < a->T; i++) {
        const int t = r0 + i;
        __m512i v = _mm512_load_si512((const void *)(buf + i * 16));
        for (int p = 0; p < pairs; p++) {
            int32_t by;
            memcpy(&by, a->hotby + (size_t)t * HOT + 2 * p, sizeof by);
            v = _mm512_dpwssd_epi32(v, hot[p], _mm512_set1_epi32(by));
        }
        for (int e = a->first[t]; e < a->first[t + 1]; e++) {
            v = _mm512_dpwssd_epi32(v, weights_of(w, a->extra[e].j), _mm512_set1_epi32(a->extra[e].by & 0xffff));
        }
        const __m512 y = _mm512_fmadd_ps(_mm512_mul_ps(_mm512_cvtepi32_ps(v), _mm512_set1_ps(a->scale[t])), sw, bias);
        if (o->Y) {
            _mm512_mask_storeu_ps(o->Y + (size_t)t * (size_t)m->out + (size_t)c0, mk, y);
            continue;
        }
        const __m512i g = _mm512_cvtps_epi32(_mm512_fmadd_ps(gelu(y, a0, a1, s0, s1), inv, low));
        _mm_mask_storeu_epi8(o->next->x + (size_t)t * o->next->ld + (size_t)c0, mk, _mm512_cvtusepi32_epi8(g));
        unsigned over = _mm512_mask_cmpgt_epi32_mask(mk, g, _mm512_set1_epi32(255));
        for (; over; over &= over - 1) {
            const int j = __builtin_ctz(over);
            int32_t n[16];
            _mm512_storeu_si512((void *)n, g);
            vec_push(&o->found, ((Extra){t, c0 + j, n[j] - 255}));
        }
    }
}

/* The sums of one or two blocks of 16 rows (x0, x1) with one or two of 16
 * outputs (w0, w1). */
#define SUMS(DP) \
    for (int k = 0; k < kb; k++) { \
        _tile_loadd(4, x0 + (size_t)k * 64, (long)ld); \
        _tile_loadd(6, w0 + (size_t)k * TILE, 64); \
        DP(0, 4, 6); \
        if (two_c) { \
            _tile_loadd(7, w1 + (size_t)k * TILE, 64); \
            DP(1, 4, 7); \
        } \
        if (two_r) { \
            _tile_loadd(5, x1 + (size_t)k * 64, (long)ld); \
            DP(2, 5, 6); \
            if (two_c) DP(3, 5, 7); \
        } \
    }

A8_FN static void product(const Amx8Mat *m, const Act8 *a, const float *b, int o0, int o1, Out *o) {
    enum { CHUNK = 4 }; /* row blocks that pass while a pair of output blocks stays in the cache (amx.c) */
    const int nrb = (a->T + 15) / 16, cb0 = o0 / 16, cb1 = (o1 + 15) / 16, kb = m->kb;
    const size_t ld = a->ld;
    _Alignas(64) int32_t buf[4][256];
    amx_tiles_on();
    for (int rc = 0; rc < nrb; rc += CHUNK) {
        const int rend = rc + CHUNK < nrb ? rc + CHUNK : nrb;
        for (int cb = cb0; cb < cb1; cb += 2) {
            const bool two_c = cb + 1 < cb1;
            const int8_t *w0 = m->tiles + (size_t)cb * (size_t)kb * TILE, *w1 = w0 + (size_t)kb * TILE;
            for (int rb = rc; rb < rend; rb += 2) {
                const bool two_r = rb + 1 < rend;
                const uint8_t *x0 = a->x + (size_t)rb * 16 * ld, *x1 = x0 + 16 * ld;
                _tile_zero(0);
                _tile_zero(1);
                _tile_zero(2);
                _tile_zero(3);
                if (a->gelu) SUMS(_tile_dpbusd)
                else SUMS(_tile_dpbssd)
                _tile_stored(0, buf[0], 64);
                _tile_stored(1, buf[1], 64);
                _tile_stored(2, buf[2], 64);
                _tile_stored(3, buf[3], 64);
                put(m, a, buf[0], rb * 16, cb, b, o);
                if (two_c) put(m, a, buf[1], rb * 16, cb + 1, b, o);
                if (two_r) put(m, a, buf[2], (rb + 1) * 16, cb, b, o);
                if (two_r && two_c) put(m, a, buf[3], (rb + 1) * 16, cb + 1, b, o);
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
    m->sum = xmalloc(sizeof(float) * 16 * (size_t)m->ob);
#ifdef HAVE_AMX
    pack(m, W);
#else
    (void)W;
#endif
    return m;
}

void act8_fill(Act8 *a, const float *X, int rows) {
    act8_begin(a, rows);
#ifdef HAVE_AMX
    act_rows(a, X);
#else
    (void)X;
#endif
    act8_end(a);
}

void amx8_linear(const Amx8Mat *m, const Act8 *a, const float *b, int o0, int o1, float *Y) {
#ifdef HAVE_AMX
    Out o = {.Y = Y};
    if (o0 < o1 && a->T > 0) product(m, a, b, o0, o1, &o);
#else
    (void)m, (void)a, (void)b, (void)o0, (void)o1, (void)Y;
#endif
}

void amx8_linear_gelu(const Amx8Mat *m, const Act8 *a, const float *b, int o0, int o1, Act8 *next) {
#ifdef HAVE_AMX
    Out o = {.next = next};
    if (o0 < o1 && a->T > 0) product(m, a, b, o0, o1, &o);
    if (o.found.len) {
        pthread_mutex_lock(&next->mu);
        for (size_t i = 0; i < o.found.len; i++) found_add(next, o.found.items[i].t, o.found.items[i].j, o.found.items[i].by);
        pthread_mutex_unlock(&next->mu);
    }
    vec_free(&o.found);
#else
    (void)m, (void)a, (void)b, (void)o0, (void)o1, (void)next;
#endif
}
