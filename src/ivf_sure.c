#include "ivf_sure.h"

#include <math.h>
#include <string.h>

#if defined(__x86_64__)
#define HAVE_X86 1
#include <immintrin.h>
#endif

enum { PLANES = 8, CHUNK = 256 };

void sure_query(SureQuery *s, const float *q, uint32_t dims, Arena *a) {
    const uint32_t words = (dims + 63) / 64;
    *s = (SureQuery){.dims = dims, .words = words, .stride = bits_stride(dims), .stride2 = bits_stride2(dims)};
    uint64_t *by_plane = arena_alloc(a, sizeof(uint64_t) * PLANES * words);
    char *mem = arena_alloc_raw(a, sizeof(uint64_t) * PLANES * words + 64);
    s->planes = (uint64_t *)(void *)(mem + (64 - (uintptr_t)mem % 64) % 64);
    double step, sum;
    s->lost = sqrt(bits_planes(1, q, dims, PLANES, 5, words, by_plane, &step, &sum));
    s->step = (float)step;
    s->zero = (float)(-3.5 * sum), s->zero1 = (float)-sum;
    for (uint32_t w = 0; w < words; w++) {
        for (uint32_t p = 0; p < PLANES; p++) s->planes[PLANES * w + p] = by_plane[p * words + w];
    }
    for (uint32_t i = 0; i < dims; i++) s->qq += (double)q[i] * q[i];
}

/* Σ of the row's numbers (0 to 7, their bits in x and in y, high then low)
 * times the query's (0 to 255). */
static inline __attribute__((always_inline)) uint32_t products(const SureQuery *s, const uint8_t *x, const uint8_t *y) {
    uint32_t u = 0;
    for (uint32_t w = 0; w < s->words; w++) {
        uint64_t b[3];
        memcpy(&b[2], x + 8 * (size_t)w, 8);
        memcpy(&b[1], y + 8 * (size_t)w, 8);
        memcpy(&b[0], y + 8 * (size_t)(s->words + w), 8);
        for (uint32_t p = 0; p < PLANES; p++) {
            const uint64_t q = s->planes[PLANES * (size_t)w + p];
            const int n = 4 * __builtin_popcountll(b[2] & q) + 2 * __builtin_popcountll(b[1] & q) + __builtin_popcountll(b[0] & q);
            u += (uint32_t)n << p;
        }
    }
    return u;
}

/* … times the signs alone. */
static inline __attribute__((always_inline)) uint32_t signs(const SureQuery *s, const uint8_t *x) {
    uint32_t u = 0;
    for (uint32_t w = 0; w < s->words; w++) {
        uint64_t b;
        memcpy(&b, x + 8 * (size_t)w, 8);
        for (uint32_t p = 0; p < PLANES; p++) u += (uint32_t)__builtin_popcountll(b & s->planes[PLANES * (size_t)w + p]) << p;
    }
    return u;
}

static inline __attribute__((always_inline)) void all_products(const SureQuery *s, const uint8_t *x, const uint8_t *y, uint32_t n, uint32_t *u) {
    for (uint32_t i = 0; i < n; i++) u[i] = y ? products(s, x + i * s->stride, y + i * s->stride2) : signs(s, x + i * s->stride);
}

#ifdef HAVE_X86
__attribute__((target("popcnt"))) static void products_popcnt(const SureQuery *s, const uint8_t *x, const uint8_t *y, uint32_t n, uint32_t *u) {
    all_products(s, x, y, n, u);
}

/* (a word's 8 planes at once) */
__attribute__((target("avx512f,avx512vpopcntdq"))) static void products_vpopcnt(const SureQuery *s, const uint8_t *x, const uint8_t *y, uint32_t n, uint32_t *u) {
    const __m512i by = _mm512_setr_epi64(0, 1, 2, 3, 4, 5, 6, 7);
    for (uint32_t i = 0; i < n; i++, x += s->stride, y += s->stride2) {
        __m512i sum = _mm512_setzero_si512();
        _mm_prefetch((const char *)y + 4 * s->stride2, _MM_HINT_T0);
        for (uint32_t w = 0; w < s->words; w++) {
            long long b[3];
            memcpy(&b[2], x + 8 * (size_t)w, 8);
            memcpy(&b[1], y + 8 * (size_t)w, 8);
            memcpy(&b[0], y + 8 * (size_t)(s->words + w), 8);
            const __m512i q = _mm512_load_si512((const void *)(s->planes + PLANES * (size_t)w));
            const __m512i top = _mm512_popcnt_epi64(_mm512_and_si512(q, _mm512_set1_epi64(b[2])));
            const __m512i high = _mm512_popcnt_epi64(_mm512_and_si512(q, _mm512_set1_epi64(b[1])));
            const __m512i low = _mm512_popcnt_epi64(_mm512_and_si512(q, _mm512_set1_epi64(b[0])));
            __m512i n3 = _mm512_add_epi64(_mm512_add_epi64(top, top), high);
            n3 = _mm512_add_epi64(_mm512_add_epi64(n3, n3), low);
            sum = _mm512_add_epi64(sum, n3);
        }
        u[i] = (uint32_t)_mm512_reduce_add_epi64(_mm512_sllv_epi64(sum, by));
    }
}

__attribute__((target("avx512f,avx512vpopcntdq"))) static void signs_vpopcnt(const SureQuery *s, const uint8_t *x, uint32_t n, uint32_t *u) {
    const __m512i by = _mm512_setr_epi64(0, 1, 2, 3, 4, 5, 6, 7);
    for (uint32_t i = 0; i < n; i++, x += s->stride) {
        __m512i sum = _mm512_setzero_si512();
        for (uint32_t w = 0; w < s->words; w++) {
            long long b;
            memcpy(&b, x + 8 * (size_t)w, 8);
            const __m512i q = _mm512_load_si512((const void *)(s->planes + PLANES * (size_t)w));
            sum = _mm512_add_epi64(sum, _mm512_popcnt_epi64(_mm512_and_si512(q, _mm512_set1_epi64(b))));
        }
        u[i] = (uint32_t)_mm512_reduce_add_epi64(_mm512_sllv_epi64(sum, by));
    }
}
#endif

uint32_t sure_kernels(void) {
#ifdef HAVE_X86
    return __builtin_cpu_supports("avx512vpopcntdq") && __builtin_cpu_supports("avx512f") ? 3 : __builtin_cpu_supports("popcnt") ? 2 : 1;
#else
    return 1;
#endif
}

void sure_sums(uint32_t kernel, const SureQuery *s, const uint8_t *codes, const uint8_t *codes2, uint32_t n, uint32_t *u) {
#ifdef HAVE_X86
    if (kernel == 2) {
        if (codes2) products_vpopcnt(s, codes, codes2, n, u);
        else signs_vpopcnt(s, codes, n, u);
        return;
    }
    if (kernel == 1) {
        products_popcnt(s, codes, codes2, n, u);
        return;
    }
#endif
    (void)kernel;
    all_products(s, codes, codes2, n, u);
}

/* What the query is to a list's centroid. */
typedef struct Seen {
    float base, half, W, round, lost, across, step, zero;
} Seen;

/* A block of rows' numbers. */
typedef struct Block {
    uint32_t u[CHUNK];
    float a[CHUNK], b[CHUNK], err[CHUNK], ones[CHUNK];
} Block;

/* (apart from the loops that need them: sqrtf may set errno, and is no
 * vector code then) */
static inline __attribute__((always_inline)) void roots_plain(float *x, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) x[i] = sqrtf(x[i]);
}

#ifdef HAVE_X86
__attribute__((target("avx2,fma"))) static inline void roots_avx2(float *x, uint32_t n) {
    for (uint32_t i = 0; i < n; i += 8) _mm256_store_ps(x + i, _mm256_sqrt_ps(_mm256_load_ps(x + i)));
}
#endif

static inline __attribute__((always_inline)) void bounds(const Seen *restrict q, const Block *restrict k, const float *restrict r, uint32_t m, float *restrict est,
                                                         float *low, float *high, void (*roots)(float *, uint32_t)) {
    _Alignas(32) float tan[CHUNK], cos[CHUNK], half[CHUNK], end[CHUNK], left[CHUNK];
    const float W2 = q->W * q->W;
    memset(cos, 0, sizeof cos); /* (roots are taken 8 at a time) */
    memset(left, 0, sizeof left);
    for (uint32_t i = 0; i < m; i++) {
        const float R = r[i] + 1e-20f; /* (x = c: err is 0, and R is 0 where it counts) */
        est[i] = q->base + k->b[i] - k->a[i] * (q->step * ((float)k->u[i] - 127.5f * k->ones[i]) + q->zero);
        half[i] = q->half + R * R / 2;
        tan[i] = k->err[i] * q->across / R;
        cos[i] = 1 + tan[i] * tan[i];
    }
    roots(cos, m);
    for (int e = 0; e < (high ? 2 : 1); e++) {
        float *restrict out = e ? high : low;
        const float sign = e ? -1 : 1; /* (the least of e·w: as the most of e·(−w)) */
        for (uint32_t i = 0; i < m; i++) {
            /* (from W · cos θ on it is W: the same as there) */
            const float x = sign * (half[i] - est[i]) / (cos[i] * (r[i] + 1e-20f)) + q->lost, top = q->W / cos[i];
            const float y = x < top ? x : top;
            end[i] = y;
            left[i] = fabsf(W2 - y * y);
        }
        roots(left, m);
        for (uint32_t i = 0; i < m; i++) {
            const float R = r[i], most = (end[i] + left[i] * tan[i]) / cos[i];
            out[i] = half[i] - sign * (R * most + q->round + 1e-5f * R * R);
        }
    }
}

static void bounds_plain(const Seen *q, const Block *k, const float *r, uint32_t m, float *est, float *low, float *high) {
    bounds(q, k, r, m, est, low, high, roots_plain);
}

#ifdef HAVE_X86
__attribute__((target("avx2,fma"))) static void bounds_avx2(const Seen *q, const Block *k, const float *r, uint32_t m, float *est, float *low, float *high) {
    bounds(q, k, r, m, est, low, high, roots_avx2);
}
#endif

void sure_rows(const SureQuery *s, const uint8_t *codes, const uint8_t *codes2, const float *r, uint32_t n, double base, double w2,
               double mm, float *est, float *low, float *high) {
    const Seen q = {.base = (float)base, .half = (float)(w2 / 2), .W = (float)sqrt(w2 > 0 ? w2 : 0),
                    .round = (float)((1 + s->dims / 1024.0) * 1e-5 * (s->qq + mm + w2)), .lost = (float)(s->lost * (1 + 1e-6)),
                    .across = sqrtf((float)(s->dims - 1)), .step = codes2 ? s->step : 2 * s->step, .zero = codes2 ? s->zero : s->zero1};
    const uint32_t kernel = sure_kernels() - 1;
    Block k;
    for (uint32_t at = 0; at < n; at += CHUNK) {
        const uint32_t m = n - at < CHUNK ? n - at : CHUNK;
        const uint8_t *x = codes + at * s->stride, *y = codes2 ? codes2 + at * s->stride2 : NULL;
        sure_sums(kernel, s, x, y, m, k.u);
        const uint8_t *num = y ? y + 16 * (size_t)s->words : x + 8 * (size_t)s->words;
        const size_t apart = y ? s->stride2 : s->stride;
        for (uint32_t i = 0; i < m; i++) {
            BitNum b;
            memcpy(&b, num + i * apart, sizeof b);
            k.a[i] = b.a, k.b[i] = b.b, k.err[i] = b.err, k.ones[i] = b.ones;
        }
#ifdef HAVE_X86
        if (__builtin_cpu_supports("avx2") && __builtin_cpu_supports("fma")) bounds_avx2(&q, &k, r + at, m, est + at, low + at, high ? high + at : NULL);
        else
#endif
            bounds_plain(&q, &k, r + at, m, est + at, low + at, high ? high + at : NULL);
    }
}
