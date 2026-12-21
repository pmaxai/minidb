/* Many vectors in 8 bits against one query: the lists' means and the sample
 * rows of an ivf index as method ivf_est reads them, a quarter of the bytes
 * of the floats (the pass over them waits for memory). Products are off by
 * about 0.0006 for unit vectors of 384 dimensions (less for the shorter ones
 * relative to the mean of all rows), which is nothing beside the spread of
 * a list's rows; the exact search uses the bf16 copy, whose
 * errors have bounds. Only with AVX-512 VNNI. */
#include "ivf_int.h"

#include <math.h>
#include <stdlib.h>

#include "util.h"

#if defined(__x86_64__)
#define HAVE_X86 1
#include <immintrin.h>
#endif

struct IvfBytes {
    int n;
    uint32_t dims, pad; /* bytes per row, a multiple of 64 */
    int8_t *code;
    float *scale;       /* per row: value = code · scale */
    int32_t *sum;       /* per row: Σ code */
};

void ivf_bytes_free(IvfBytes *b) {
    if (!b) return;
    free(b->code);
    free(b->scale);
    free(b->sum);
    free(b);
}

static float largest(const float *x, uint32_t n) {
    float m = 0;
    for (uint32_t i = 0; i < n; i++) m = fabsf(x[i]) > m ? fabsf(x[i]) : m;
    return m > 0 ? m : 1;
}

IvfBytes *ivf_bytes_make(const float *x, int n, uint32_t dims) {
#ifdef HAVE_X86
    if (!__builtin_cpu_supports("avx512vnni") || !__builtin_cpu_supports("avx512f")) return NULL;
#else
    return NULL;
#endif
    if (dims > 32768) return NULL; /* (sums of 16 lanes stay below 2^31) */
    IvfBytes *b = xcalloc(1, sizeof *b);
    b->n = n;
    b->dims = dims;
    b->pad = (dims + 63) / 64 * 64;
    b->code = xcalloc((size_t)n + 1, b->pad);
    b->scale = xmalloc(sizeof(float) * (size_t)(n + 1));
    b->sum = xcalloc((size_t)n + 1, sizeof(int32_t));
    for (int r = 0; r < n; r++) ivf_bytes_set(b, r, x + (size_t)r * dims);
    return b;
}

void ivf_bytes_set(IvfBytes *b, int r, const float *x) {
    const float s = largest(x, b->dims) / 127;
    int8_t *c = b->code + (size_t)r * b->pad;
    int32_t sum = 0;
    for (uint32_t i = 0; i < b->dims; i++) {
        c[i] = (int8_t)lrintf(x[i] / s);
        sum += c[i];
    }
    b->sum[r] = sum;
    b->scale[r] = s;
}

#ifdef HAVE_X86
#define VNNI __attribute__((target("avx512f,avx512bw,avx512vnni")))
/* out[r] = Σ q·code of row r, q in 0 … 255. */
VNNI static void dots_vnni(const uint8_t *q, const int8_t *c, uint32_t pad, int n, int32_t *out) {
    enum { AHEAD = 32 * 64 };
    int r = 0;
    for (; r + 4 <= n; r += 4, c += 4 * (size_t)pad) {
        __m512i a0 = _mm512_setzero_si512(), a1 = a0, a2 = a0, a3 = a0;
        for (uint32_t i = 0; i < pad; i += 64) {
            for (size_t k = 0; k < 4; k++) _mm_prefetch((const char *)c + k * pad + i + AHEAD, _MM_HINT_T0);
            __m512i x = _mm512_loadu_si512(q + i);
            a0 = _mm512_dpbusd_epi32(a0, x, _mm512_loadu_si512(c + i));
            a1 = _mm512_dpbusd_epi32(a1, x, _mm512_loadu_si512(c + pad + i));
            a2 = _mm512_dpbusd_epi32(a2, x, _mm512_loadu_si512(c + 2 * (size_t)pad + i));
            a3 = _mm512_dpbusd_epi32(a3, x, _mm512_loadu_si512(c + 3 * (size_t)pad + i));
        }
        out[r] = _mm512_reduce_add_epi32(a0);
        out[r + 1] = _mm512_reduce_add_epi32(a1);
        out[r + 2] = _mm512_reduce_add_epi32(a2);
        out[r + 3] = _mm512_reduce_add_epi32(a3);
    }
    for (; r < n; r++, c += pad) {
        __m512i a = _mm512_setzero_si512();
        for (uint32_t i = 0; i < pad; i += 64) a = _mm512_dpbusd_epi32(a, _mm512_loadu_si512(q + i), _mm512_loadu_si512(c + i));
        out[r] = _mm512_reduce_add_epi32(a);
    }
}
#endif

const uint8_t *ivf_bytes_query(const float *q, uint32_t dims, Arena *a, float *step) {
    uint8_t *u = arena_alloc(a, (dims + 63) / 64 * 64);
    *step = largest(q, dims) / 127;
    const float inv = 1 / *step;
    for (uint32_t i = 0; i < dims; i++) u[i] = (uint8_t)(lrintf(q[i] * inv) + 128);
    return u;
}

void ivf_bytes_dots(const IvfBytes *b, const uint8_t *q, float step, Arena *a, float *out) {
#ifdef HAVE_X86
    int32_t *s = arena_alloc_raw(a, sizeof(int32_t) * (size_t)(b->n + 1));
    dots_vnni(q, b->code, b->pad, b->n, s);
    for (int r = 0; r < b->n; r++) out[r] = (float)(s[r] - 128 * b->sum[r]) * (b->scale[r] * step);
#else
    (void)b, (void)q, (void)step, (void)a, (void)out;
#endif
}
