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

struct Amx8Mat {
    int out, in;
    int ob, kb;     /* blocks of 16 outputs and of 64 inputs */
    int8_t *tiles;  /* (not owned) tile (o, k) at (o·kb + k)·1024: row r, byte 4n + i holds W[16o + n][64k + 4r + i] */
    float *scale;   /* per output (padded to 16): W = number · scale */
    float *sum;     /* per output: its numbers' sum · scale */
    int32_t *isum;  /* … and as an integer (VNNI sums of signed inputs) */
    float noise;    /* amx8_noise */
};

/* What number j of row t was cut off by, in units of the row's scale. */
typedef struct Extra {
    int t, j, by;
} Extra;

/* Inputs cut off in many rows (`HOT` of them at most) are multiplied for
 * every row, as pairs; the others from a list per row. */
enum { TILE = 1024, HOT = 4 };
/* Up to so many rows are multiplied in tiles of just as many rows; with
 * more, the last block is filled up with zeros. */
enum { FEW = 32 };

struct Act8 {
    int T, in;
    bool gelu;    /* 0 … 255 for −GELU_LOW … GELU_CUT, else −128 … 127 */
    int kb;       /* blocks of 64 inputs */
    uint8_t *x;   /* tile (r, k) at (r·kb + k)·1024: rows 16r … (zeros past the last), inputs 64k … */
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
#define CUT 8.0f
#define GELU_CUT 3.0f
#define GELU_LOW 0.17f
#define GELU_UNIT (255 / (GELU_CUT + GELU_LOW)) /* numbers per 1.0 */

void amx8_free(Amx8Mat *m) {
    if (!m) return;
    free(m->scale);
    free(m->sum);
    free(m->isum);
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


Act8 *act8_make(int T, int in, bool gelu) {
    Act8 *a = xcalloc(1, sizeof *a);
    a->in = in;
    a->gelu = gelu;
    a->kb = (in + 63) / 64;
    a->x = xaligned(((size_t)T + 15) / 16 * (size_t)a->kb * TILE + 64, 0);
    a->scale = xmalloc(sizeof(float) * (size_t)(T + 1));
    a->first = xmalloc(sizeof(int) * (size_t)(T + 1));
    a->hotby = xmalloc(sizeof(int16_t) * HOT * (size_t)(T + 1));
    a->count = xcalloc((size_t)in, sizeof(int));
    pthread_mutex_init(&a->mu, NULL);
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    if (gelu) pthread_once(&once, phi_init);
    return a;
}

/* Inputs 64k … 64k + 63 of row t. */
static inline uint8_t *line_of(const Act8 *a, int t, int k) {
    return a->x + ((size_t)(t / 16) * (size_t)a->kb + (size_t)k) * TILE + (size_t)(t % 16) * 64;
}

/* T rows are coming. */
void act8_begin(Act8 *a, int rows) {
    a->T = rows;
    a->found.len = 0;
    for (int t = rows; rows > FEW && t % 16; t++) {
        for (int k = 0; k < a->kb; k++) memset(line_of(a, t, k), 0, 64);
    }
    if (a->gelu) {
        for (int t = 0; t < rows; t++) {
            a->scale[t] = 1 / GELU_UNIT;
            if (a->in % 64) memset(line_of(a, t, a->kb - 1), 0, 64); /* (products write only what there is) */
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

#define A8_FN __attribute__((target("amx-tile,amx-int8,avx512f,avx512bw,avx512vl,avx512dq,avx512vnni")))

bool amx8_ready(void) {
    unsigned a, b, c, d;
    if (!amx_has_tiles() || !__get_cpuid_count(7, 0, &a, &b, &c, &d)) return false;
    return ((d >> 25) & 1) && ((c >> 11) & 1); /* AMX-INT8, AVX512_VNNI */
}

/* ---- the weights ---- */

A8_FN static inline __mmask16 first16(int n) { return n >= 16 ? (__mmask16)0xffff : n > 0 ? (__mmask16)((1u << n) - 1u) : 0; }

/* The largest size among n floats, *squares the sum of their squares. A
 * model is read here for the first time: line by line well ahead. */
A8_FN static float largest(const float *x, int n, float *squares) {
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
A8_FN static inline __m512i bytes64(const float *x, int n, __m512 inv) {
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

A8_FN static void pack(Amx8Mat *m, const float *W) {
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
        _mm512_storeu_ps(m->sum + 16 * ob, _mm512_mul_ps(_mm512_cvtepi32_ps(sum), _mm512_loadu_ps(m->scale + 16 * ob)));
        _mm512_storeu_si512((void *)(m->isum + 16 * ob), sum);
    }
}

/* ---- the inputs ---- */

/* The largest size of the n numbers at x, and their sizes' sum (four
 * sums side by side: one would wait for its last addition). */
A8_FN static float sizes(const float *x, int n, float *total) {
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

A8_FN static void act_rows(Act8 *a, const float *X) {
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
                for (; over; over &= over - 1) found_add(a, t, i + __builtin_ctz(over), b[__builtin_ctz(over)]);
            }
        }
        for (int i = 0; i < in; i += 64) _mm512_store_si512((void *)line_of(a, t, i / 64), bytes64(x + i, in - i, inv));
    }
}

/* ---- the product ---- */

/* The weights of input j for the 16 outputs whose tiles start at w. */
A8_FN static inline __m512i weights_of(const int8_t *w, int j) {
    const unsigned u = (unsigned)j;
    const __m512i line = _mm512_load_si512((const void *)(w + (size_t)(u / 64) * TILE + (size_t)(u % 64 / 4) * 64));
    return _mm512_srai_epi32(_mm512_sll_epi32(line, _mm_cvtsi32_si128((int)(24 - 8 * (u % 4)))), 24);
}

/* Where a product's results go: floats, or GELU'd bytes of next (and
 * what was cut off). */
typedef struct Out {
    float *Y;
    Act8 *next;
    VEC(Extra) found;
} Out;

/* The numbers of 16 rows' sums that went beyond a byte. */
A8_FN static __attribute__((noinline)) void find_over(const int32_t *g, int rows, __mmask16 mk, int t, int c0, Out *o) {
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
A8_FN static inline __attribute__((always_inline)) void put_rows(const Amx8Mat *m, const Act8 *a, int32_t *s, int t0, int rows,
                                                                 int cb, const float *b, Out *o, const int pairs,
                                                                 const bool whole, const bool gelu) {
    const int c0 = cb * 16;
    const __mmask16 mk = whole ? (__mmask16)0xffff : first16(m->out - c0);
    const __m512 sw = _mm512_loadu_ps(m->scale + c0);
    __m512 bias = _mm512_maskz_loadu_ps(mk, b + c0);
    if (a->gelu) bias = _mm512_fnmadd_ps(_mm512_loadu_ps(m->sum + c0), _mm512_set1_ps(GELU_LOW), bias);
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
    uint8_t *y8 = gelu ? line_of(o->next, t0, c0 / 64) + c0 % 64 : NULL; /* t0 starts a tile */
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
        if (whole) _mm_store_si128((__m128i *)(void *)(y8 + 64 * (size_t)i), _mm512_cvtusepi32_epi8(g));
        else _mm_mask_storeu_epi8(y8 + 64 * (size_t)i, mk, _mm512_cvtusepi32_epi8(g));
    }
    if (gelu && _mm512_mask_cmpgt_epi32_mask(mk, most, _mm512_set1_epi32(255))) find_over(s, rows, mk, t0, c0, o);
}

A8_FN static void put(const Amx8Mat *m, const Act8 *a, int32_t *s, int t0, int cb, const float *b, Out *o) {
    const int rows = a->T - t0 < 16 ? a->T - t0 : 16;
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

A8_FN static void put_block(const Amx8Mat *m, const Act8 *a, Block *k, const float *b, Out *o) {
    put(m, a, k->s[0], k->rb * 16, k->cb, b, o);
    if (k->two_c) put(m, a, k->s[1], k->rb * 16, k->cb + 1, b, o);
    if (k->two_r) put(m, a, k->s[2], (k->rb + 1) * 16, k->cb, b, o);
    if (k->two_r && k->two_c) put(m, a, k->s[3], (k->rb + 1) * 16, k->cb + 1, b, o);
}

/* Few rows (a short text's): the sums by VNNI, each row's 4 input bytes
 * at a time against a row of a weight tile (16 outputs × 4 inputs, the
 * same packed weights), every row's sums in a register, no tiles stored
 * and read back. vpdpbusd multiplies unsigned by signed bytes: signed
 * inputs go in as x + 128, and 128 · Σw comes off. */
A8_FN static inline __attribute__((always_inline)) void few_block(const Amx8Mat *m, const Act8 *a, int cb, int32_t *s,
                                                                  const int rows) {
    __m512i acc[16];
    for (int t = 0; t < rows; t++) acc[t] = _mm512_setzero_si512();
    const int8_t *w = m->tiles + (size_t)cb * (size_t)m->kb * TILE;
    const uint32_t flip = a->gelu ? 0 : 0x80808080u;
    for (int k = 0; k < m->kb; k++) {
        const uint8_t *x = a->x + (size_t)k * TILE; /* rows 0-15 of input block k, 64 bytes apart */
        for (int r = 0; r < 16; r++) {
            const __m512i wv = _mm512_load_si512((const void *)(w + (size_t)k * TILE + 64 * (size_t)r));
            for (int t = 0; t < rows; t++) {
                uint32_t x4;
                memcpy(&x4, x + 64 * (size_t)t + 4 * (size_t)r, 4);
                acc[t] = _mm512_dpbusd_epi32(acc[t], _mm512_set1_epi32((int)(x4 ^ flip)), wv);
            }
        }
    }
    const __m512i off = a->gelu ? _mm512_setzero_si512() : _mm512_slli_epi32(_mm512_loadu_si512((const void *)(m->isum + 16 * cb)), 7);
    for (int t = 0; t < rows; t++) _mm512_store_si512((void *)(s + 16 * t), _mm512_sub_epi32(acc[t], off));
}

A8_FN static void product_few(const Amx8Mat *m, const Act8 *a, const float *b, int o0, int o1, Out *o) {
    _Alignas(64) int32_t s[16 * 16];
    for (int cb = o0 / 16; cb < (o1 + 15) / 16; cb++) {
        if (a->T <= 8) few_block(m, a, cb, s, 8); /* (rows past T: sums nobody reads) */
        else few_block(m, a, cb, s, 16);
        put(m, a, s, 0, cb, b, o);
    }
}

/* A block's sums are put out while the tiles are busy with the next block:
 * right after the tiles stored them, vector instructions would wait for
 * them (16 rows or fewer: a quarter faster than at once). */
int amx8_few_now = 16; /* (exploration: rows up to which products use VNNI; A/B) */
A8_FN static void product(const Amx8Mat *m, const Act8 *a, const float *b, int o0, int o1, Out *o) {
    static int env = -1;
    if (env < 0) {
        env = getenv("A8_FEW") != NULL;
        if (env) amx8_few_now = atoi(getenv("A8_FEW"));
    }
    if (a->T <= amx8_few_now) {
        product_few(m, a, b, o0, o1, o);
        return;
    }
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

float amx8_noise(const Amx8Mat *m) { return m->noise; }

size_t amx8_room(int out, int in) { return (size_t)((out + 15) / 16) * (size_t)((in + 63) / 64) * TILE; }

Amx8Mat *amx8_pack(const float *W, int out, int in, void *room) {
    if (!amx8_ready() || out <= 0 || in <= 0) return NULL;
    Amx8Mat *m = xcalloc(1, sizeof *m);
    m->out = out;
    m->in = in;
    m->ob = (out + 15) / 16;
    m->kb = (in + 63) / 64;
    m->tiles = room;
    m->scale = xmalloc(sizeof(float) * 16 * (size_t)m->ob);
    m->sum = xmalloc(sizeof(float) * 16 * (size_t)m->ob);
    m->isum = xmalloc(sizeof(int32_t) * 16 * (size_t)m->ob);
    pack(m, W);
    return m;
}

void act8_fill(Act8 *a, const float *X, int rows) {
    act8_begin(a, rows);
    act_rows(a, X);
    act8_end(a);
}

void amx8_linear(const Amx8Mat *m, const Act8 *a, const float *b, int o0, int o1, float *Y) {
    Out o = {.Y = Y};
    if (o0 < o1 && a->T > 0) product(m, a, b, o0, o1, &o);
}

void amx8_linear_gelu(const Amx8Mat *m, const Act8 *a, const float *b, int o0, int o1, Act8 *next) {
    Out o = {.next = next};
    if (o0 < o1 && a->T > 0) product(m, a, b, o0, o1, &o);
    if (o.found.len) {
        pthread_mutex_lock(&next->mu);
        for (size_t i = 0; i < o.found.len; i++) found_add(next, o.found.items[i].t, o.found.items[i].j, o.found.items[i].by);
        pthread_mutex_unlock(&next->mu);
    }
    vec_free(&o.found);
}
#else
/* (never called where amx8_ready is false) */
bool amx8_ready(void) { return false; }
size_t amx8_room(int out, int in) { return (void)out, (void)in, 0; }
Amx8Mat *amx8_pack(const float *W, int out, int in, void *room) { return (void)W, (void)out, (void)in, (void)room, NULL; }
void amx8_free(Amx8Mat *m) { (void)m; }
float amx8_noise(const Amx8Mat *m) { return (void)m, 1; }
Act8 *act8_make(int T, int in, bool gelu) { return (void)T, (void)in, (void)gelu, NULL; }
void act8_free(Act8 *a) { (void)a; }
void act8_fill(Act8 *a, const float *X, int rows) { (void)a, (void)X, (void)rows; }
void act8_begin(Act8 *a, int rows) { (void)a, (void)rows; }
void act8_end(Act8 *a) { (void)a; }
void amx8_linear(const Amx8Mat *m, const Act8 *a, const float *b, int o0, int o1, float *Y) {
    (void)m, (void)a, (void)b, (void)o0, (void)o1, (void)Y;
}
void amx8_linear_gelu(const Amx8Mat *m, const Act8 *a, const float *b, int o0, int o1, Act8 *next) {
    (void)m, (void)a, (void)b, (void)o0, (void)o1, (void)next;
}
#endif
