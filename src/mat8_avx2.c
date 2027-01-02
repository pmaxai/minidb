/* 8-bit products with AVX2, on processors that have AVX-VNNI with its
 * instruction for them: see mat8.h, mat8_int.h.
 *
 * AVX2 alone adds up two products of bytes in 16 bits: enough for inputs
 * of 0 … 255 if no two weights next to each other add up to more than 128
 * (or less than −128). An output's scale sees to that. Its largest weights
 * are few and seldom neighbours, so little is lost to −127 … 127 (−63 …
 * 63 for all: stage 7's worst cosine 0.9927 instead of 0.997). */
#include "mat8_int.h"

#if defined(__x86_64__)
#include <cpuid.h>
#include <immintrin.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

static bool use_vnni;

/* 2^y for y ≤ 0 (amx_attention.c's cubic). */
__attribute__((target("avx2,fma"))) static inline __m256 exp2_neg(__m256 y) {
    y = _mm256_max_ps(y, _mm256_set1_ps(-126.0f));
    const __m256 whole = _mm256_floor_ps(y), f = _mm256_sub_ps(y, whole);
    __m256 p = _mm256_fmadd_ps(_mm256_set1_ps(0.07802449f), f, _mm256_set1_ps(0.22606727f));
    p = _mm256_fmadd_ps(p, f, _mm256_set1_ps(0.69583344f));
    p = _mm256_fmadd_ps(p, f, _mm256_set1_ps(0.99992526f));
    const __m256i e = _mm256_slli_epi32(_mm256_add_epi32(_mm256_cvtps_epi32(whole), _mm256_set1_epi32(127)), 23);
    return _mm256_mul_ps(p, _mm256_castsi256_ps(e));
}

__attribute__((target("avx2,fma"))) static inline void turn8(const float *x, size_t step, float *to, size_t tostep) {
    __m256 r[8], t[8];
    for (size_t i = 0; i < 8; i++) r[i] = _mm256_loadu_ps(x + i * step);
    for (int i = 0; i < 8; i += 2) {
        t[i] = _mm256_unpacklo_ps(r[i], r[i + 1]);
        t[i + 1] = _mm256_unpackhi_ps(r[i], r[i + 1]);
    }
    for (int i = 0; i < 8; i += 4) {
        r[i] = _mm256_shuffle_ps(t[i], t[i + 2], 0x44);
        r[i + 1] = _mm256_shuffle_ps(t[i], t[i + 2], 0xEE);
        r[i + 2] = _mm256_shuffle_ps(t[i + 1], t[i + 3], 0x44);
        r[i + 3] = _mm256_shuffle_ps(t[i + 1], t[i + 3], 0xEE);
    }
    for (size_t i = 0; i < 4; i++) {
        _mm256_store_ps(to + i * tostep, _mm256_permute2f128_ps(r[i], r[i + 4], 0x20));
        _mm256_store_ps(to + (i + 4) * tostep, _mm256_permute2f128_ps(r[i], r[i + 4], 0x31));
    }
}

__attribute__((target("avx2,fma"))) static inline void to_bytes(const float *x, __m256 inv, int8_t *to) {
    const __m256i a = _mm256_cvtps_epi32(_mm256_mul_ps(_mm256_loadu_ps(x), inv));
    const __m256i b = _mm256_cvtps_epi32(_mm256_mul_ps(_mm256_loadu_ps(x + 8), inv));
    const __m256i w = _mm256_permute4x64_epi64(_mm256_packs_epi32(a, b), 0xD8);
    _mm_storeu_si128((__m128i *)(void *)to, _mm_packs_epi16(_mm256_castsi256_si128(w), _mm256_extracti128_si256(w, 1)));
}

__attribute__((target("avx2,fma"))) static inline void to_gelu(const int32_t *g, uint8_t *to) {
    const __m256i a = _mm256_load_si256((const __m256i *)(const void *)g), b = _mm256_load_si256((const __m256i *)(const void *)(g + 8));
    const __m256i w = _mm256_permute4x64_epi64(_mm256_packs_epi32(a, b), 0xD8);
    _mm_storeu_si128((__m128i *)(void *)to, _mm_packus_epi16(_mm256_castsi256_si128(w), _mm256_extracti128_si256(w, 1)));
}

/* The largest sum of two neighbours (0 and 1, 2 and 3 …) in size, numbers
 * of the other sign taken as 0. */
__attribute__((target("avx2,fma"))) static float largest_pair(const float *w, size_t n) {
    const __m256 zero = _mm256_setzero_ps();
    __m256 most = zero;
    size_t i = 0;
    for (; i + 16 <= n; i += 16) {
        const __m256 a = _mm256_loadu_ps(w + i), b = _mm256_loadu_ps(w + i + 8);
        const __m256 up = _mm256_hadd_ps(_mm256_max_ps(a, zero), _mm256_max_ps(b, zero));
        const __m256 down = _mm256_hadd_ps(_mm256_min_ps(a, zero), _mm256_min_ps(b, zero));
        most = _mm256_max_ps(most, _mm256_max_ps(up, _mm256_sub_ps(zero, down)));
    }
    float m[8], r = 0;
    _mm256_storeu_ps(m, most);
    for (int k = 0; k < 8; k++) r = m[k] > r ? m[k] : r;
    for (; i < n; i += 2) {
        const float a = w[i], b = i + 1 < n ? w[i + 1] : 0;
        const float up = (a > 0 ? a : 0) + (b > 0 ? b : 0), down = (a < 0 ? -a : 0) + (b < 0 ? -b : 0);
        r = up > r ? up : r;
        r = down > r ? down : r;
    }
    return r;
}

/* (Rounding adds at most 1 to a pair: 128.4 at most, so 128.) */
static float scale_of(const float *w, size_t n, float large) {
    const float s = large / 127, p = use_vnni ? 0 : largest_pair(w, n) / 127.4f;
    return p > s ? p : s;
}

/* The sums of 1 … 6 rows with 16 outputs (two registers): mat8_kern.h's
 * sums_of. DP(s, x, w) adds the products of x's bytes with those at w. */
enum { SUM_ROWS = 6 };
#define ROWS(DO) DO(0) DO(1) DO(2) DO(3) DO(4) DO(5)
#define SUM_START(r) __m256i a##r = c0, b##r = c1;
#define SUM_ADD(r) \
    if (R > r) { \
        int32_t four; \
        memcpy(&four, x + r * row, 4); \
        const __m256i in = _mm256_set1_epi32(four); \
        a##r = DP(a##r, in, _mm256_load_si256((const __m256i *)(const void *)w)); \
        b##r = DP(b##r, in, _mm256_load_si256((const __m256i *)(const void *)(w + 32))); \
    }
#define SUM_END(r) \
    if (R > r) { \
        _mm256_store_si256((__m256i *)(void *)(s + 16 * r), a##r); \
        _mm256_store_si256((__m256i *)(void *)(s + 16 * r + 8), b##r); \
    }
#define SUMS(NAME, TARGET) \
    __attribute__((target(TARGET), always_inline)) static inline void NAME(const uint8_t *x, size_t row, const int8_t *w, int quads, \
                                                                           const int32_t *start, int32_t *s, const int R) { \
        const __m256i ones = _mm256_set1_epi16(1); \
        const __m256i c0 = _mm256_load_si256((const __m256i *)(const void *)start); \
        const __m256i c1 = _mm256_load_si256((const __m256i *)(const void *)(start + 8)); \
        (void)ones; \
        ROWS(SUM_START) \
        for (; quads > 0; quads--, x += 4, w += 64) { ROWS(SUM_ADD) } \
        ROWS(SUM_END) \
    } \
    __attribute__((target(TARGET))) static void NAME##_of(const uint8_t *x, size_t row, const int8_t *w, int quads, const int32_t *start, \
                                                          int32_t *s, int R) { \
        switch (R) { \
        case 1: NAME(x, row, w, quads, start, s, 1); break; \
        case 2: NAME(x, row, w, quads, start, s, 2); break; \
        case 3: NAME(x, row, w, quads, start, s, 3); break; \
        case 4: NAME(x, row, w, quads, start, s, 4); break; \
        case 5: NAME(x, row, w, quads, start, s, 5); break; \
        default: NAME(x, row, w, quads, start, s, 6); break; \
        } \
    }

#define DP(s, x, w) _mm256_add_epi32(s, _mm256_madd_epi16(_mm256_maddubs_epi16(x, w), ones))
SUMS(sums7, "avx2,fma")
#undef DP
#define DP(s, x, w) _mm256_dpbusd_avx_epi32(s, x, w)
SUMS(sums8, "avx2,fma,avxvnni")
#undef DP

static void sums_of(const uint8_t *x, size_t row, const int8_t *w, int quads, const int32_t *start, int32_t *s, int R) {
    if (use_vnni) sums8_of(x, row, w, quads, start, s, R);
    else sums7_of(x, row, w, quads, start, s, R);
}

#define LESS 0
#define VEC_FN __attribute__((target("avx2,fma")))
#define VW 8
#define VROWS 6
#define VF __m256
#define V_LOAD _mm256_load_ps
#define V_STORE _mm256_store_ps
#define V_LOADU _mm256_loadu_ps
#define V_STOREU _mm256_storeu_ps
#define V_SET1 _mm256_set1_ps
#define V_FMA _mm256_fmadd_ps
#define V_SUB _mm256_sub_ps
#define V_MUL _mm256_mul_ps
#define V_ADD _mm256_add_ps
#define V_MAX _mm256_max_ps
#define V_MIN _mm256_min_ps
#define V_DIV _mm256_div_ps
#define V_ABS(v) _mm256_andnot_ps(_mm256_set1_ps(-0.0f), v)
#define V_ABOVE(a, b) (_mm256_movemask_ps(_mm256_cmp_ps(a, b, _CMP_GT_OQ)) != 0)
#define V_EXP2 exp2_neg
#define V_TURN turn8
#define V_CVT _mm256_cvtepi32_ps
#define VI __m256i
#define VI_LOAD(p) _mm256_load_si256((const __m256i *)(const void *)(p))
#define VI_STORE(p, v) _mm256_store_si256((__m256i *)(void *)(p), v)
#define VI_SET1 _mm256_set1_epi32
#define VI_MADD(s, a, b) _mm256_add_epi32(s, _mm256_madd_epi16(a, b))
#define VI_BYTE(v, j) _mm256_srai_epi32(_mm256_sll_epi32(v, _mm_cvtsi32_si128(24 - 8 * (j))), 24)
#define VI_PAIR(a, b) _mm256_blend_epi16(a, _mm256_slli_epi32(b, 16), 0xAA)
#define VI_ROUND _mm256_cvtps_epi32
#include "att_kern.h"
#include "mat8_kern.h"

static bool has_avx_vnni(void) {
    unsigned a, b, c, d;
    return __get_cpuid_count(7, 1, &a, &b, &c, &d) && ((a >> 4) & 1);
}

const Mat8Ops *mat8_avx2(void) {
    static const Mat8Ops ops = {false, pack, act_rows, product, att_run, att_room, att_keys, NULL};
    if (!__builtin_cpu_supports("avx2") || !__builtin_cpu_supports("fma")) return NULL;
    const char *env = getenv("MINIDB_INT8_ISA"); /* (for measurements) */
    use_vnni = has_avx_vnni() && !(env && strcmp(env, "avx2") == 0);
    return &ops;
}
#else
const Mat8Ops *mat8_avx2(void) { return NULL; }
#endif
