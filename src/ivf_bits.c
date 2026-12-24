#include "ivf_bits.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#if defined(__x86_64__)
#define HAVE_X86 1
#include <immintrin.h>
#endif

enum { MIN_DIMS = 64 };

static size_t words_of(uint32_t dims) { return ((size_t)dims + 63) / 64; }
size_t bits_stride(uint32_t dims) { return dims < MIN_DIMS ? 0 : words_of(dims) * 8 + sizeof(BitNum); }
size_t bits_stride2(uint32_t dims) {
    return dims < MIN_DIMS ? 0 : (words_of(dims) * 16 + sizeof(BitNum) + 63) / 64 * 64;
}

/* ---- coding ---- */

typedef struct Sums {
    float l1, rr, sc; /* Σ|e|, |e|², s·m */
} Sums;

/* The size bits of e, |e_i| in steps: v = number − 3.5. */
typedef struct Sums2 {
    float ve, vv, vc; /* v·e, |v|², v·m */
    uint32_t ones;
} Sums2;

static void sums_from(const float *x, const float *c, const float *m, uint32_t i, uint32_t dims, uint64_t *w, Sums *s) {
    for (; i < dims; i++) {
        float e = x[i] - c[i];
        bool plus = e >= 0;
        w[i / 64] |= (uint64_t)plus << (i % 64);
        s->l1 += plus ? e : -e;
        s->rr += e * e;
        s->sc += plus ? m[i] : -m[i];
    }
}

static void sizes_from(const float *x, const float *c, const float *m, uint32_t i, uint32_t dims, float inv, uint64_t *hi,
                       uint64_t *lo, Sums2 *s) {
    for (; i < dims; i++) {
        float e = x[i] - c[i], f = floorf(e * inv) + 4;
        int t = f < 0 ? 0 : f > 7 ? 7 : (int)f;
        if (e < 0 && t > 3) t = 3; /* (e so small that it was lost: t must agree with the sign) */
        float v = (float)t - 3.5f;
        hi[i / 64] |= (uint64_t)(t >> 1 & 1) << (i % 64);
        lo[i / 64] |= (uint64_t)(t & 1) << (i % 64);
        s->ones += (uint32_t)t;
        s->ve += v * e;
        s->vv += v * v;
        s->vc += v * m[i];
    }
}

#ifdef HAVE_X86
/* (Two registers per sum: an addition takes 4 cycles, and two can start in
 * each. The 16 bits of a register are stored at once.) */
__attribute__((target("avx512f"))) static uint32_t sums_avx512(const float *x, const float *c, const float *m,
                                                               uint32_t dims, uint64_t *w, Sums *s) {
    const __m512 zero = _mm512_setzero_ps();
    __m512 l0 = zero, l1 = zero, r0 = zero, r1 = zero, p0 = zero, p1 = zero, a0 = zero, a1 = zero;
    uint32_t i = 0;
#define STEP(at, L, R, P, A) \
    do { \
        __m512 vm = _mm512_loadu_ps(m + (at)), e = _mm512_sub_ps(_mm512_loadu_ps(x + (at)), _mm512_loadu_ps(c + (at))); \
        __mmask16 plus = _mm512_cmp_ps_mask(e, zero, _CMP_GE_OQ); \
        _store_mask16((__mmask16 *)(void *)w + (at) / 16, plus); \
        L = _mm512_add_ps(L, _mm512_abs_ps(e)); \
        R = _mm512_fmadd_ps(e, e, R); \
        P = _mm512_mask_add_ps(P, plus, P, vm); /* over the + signs: Σ s·m = 2 of it − Σ m */ \
        A = _mm512_add_ps(A, vm); \
    } while (0)
    for (; i + 32 <= dims; i += 32) {
        STEP(i, l0, r0, p0, a0);
        STEP(i + 16, l1, r1, p1, a1);
    }
#undef STEP
    s->l1 = _mm512_reduce_add_ps(_mm512_add_ps(l0, l1)), s->rr = _mm512_reduce_add_ps(_mm512_add_ps(r0, r1));
    p0 = _mm512_add_ps(p0, p1);
    s->sc = _mm512_reduce_add_ps(_mm512_sub_ps(_mm512_add_ps(p0, p0), _mm512_add_ps(a0, a1)));
    return i;
}

__attribute__((target("avx512f"))) static uint32_t sizes_avx512(const float *x, const float *c, const float *m,
                                                                uint32_t dims, float inv, uint64_t *hi, uint64_t *lo, Sums2 *s) {
    const __m512 zero = _mm512_setzero_ps(), vinv = _mm512_set1_ps(inv), four = _mm512_set1_ps(4), half = _mm512_set1_ps(3.5f);
    const __m512i top = _mm512_set1_epi32(7), three = _mm512_set1_epi32(3), two = _mm512_set1_epi32(2), one = _mm512_set1_epi32(1);
    __m512 e0 = zero, e1 = zero, v0 = zero, v1 = zero, c0 = zero, c1 = zero;
    __m512i ones = _mm512_setzero_si512();
    uint32_t i = 0;
    /* (above 0 cutting off the fraction rounds down; a tiny negative e is
     * lost in the sum: at most 3, as its sign says) */
#define STEP(at, E, V, C) \
    do { \
        __m512 e = _mm512_sub_ps(_mm512_loadu_ps(x + (at)), _mm512_loadu_ps(c + (at))); \
        __m512i t = _mm512_cvttps_epi32(_mm512_max_ps(_mm512_fmadd_ps(e, vinv, four), zero)); \
        t = _mm512_min_epi32(t, _mm512_mask_mov_epi32(top, _mm512_cmp_ps_mask(e, zero, _CMP_LT_OQ), three)); \
        __m512 v = _mm512_sub_ps(_mm512_cvtepi32_ps(t), half); \
        _store_mask16((__mmask16 *)(void *)hi + (at) / 16, _mm512_test_epi32_mask(t, two)); \
        _store_mask16((__mmask16 *)(void *)lo + (at) / 16, _mm512_test_epi32_mask(t, one)); \
        ones = _mm512_add_epi32(ones, t); \
        E = _mm512_fmadd_ps(v, e, E); \
        V = _mm512_fmadd_ps(v, v, V); \
        C = _mm512_fmadd_ps(v, _mm512_loadu_ps(m + (at)), C); \
    } while (0)
    for (; i + 32 <= dims; i += 32) {
        STEP(i, e0, v0, c0);
        STEP(i + 16, e1, v1, c1);
    }
#undef STEP
    s->ones = (uint32_t)_mm512_reduce_add_epi32(ones);
    s->ve = _mm512_reduce_add_ps(_mm512_add_ps(e0, e1)), s->vv = _mm512_reduce_add_ps(_mm512_add_ps(v0, v1));
    s->vc = _mm512_reduce_add_ps(_mm512_add_ps(c0, c1));
    return i;
}

__attribute__((target("avx2,fma"))) static float sum8(__m256 v) {
    __m128 h = _mm_add_ps(_mm256_castps256_ps128(v), _mm256_extractf128_ps(v, 1));
    h = _mm_add_ps(h, _mm_movehl_ps(h, h));
    return _mm_cvtss_f32(_mm_add_ss(h, _mm_shuffle_ps(h, h, 1)));
}

__attribute__((target("avx2,fma"))) static uint32_t sums_avx2(const float *x, const float *c, const float *m,
                                                              uint32_t dims, uint64_t *w, Sums *s) {
    __m256 l1 = _mm256_setzero_ps(), rr = l1, sc = l1;
    const __m256 sign = _mm256_set1_ps(-0.0f);
    uint32_t i = 0;
    for (; i + 8 <= dims; i += 8) {
        __m256 vm = _mm256_loadu_ps(m + i), e = _mm256_sub_ps(_mm256_loadu_ps(x + i), _mm256_loadu_ps(c + i));
        __m256 ge = _mm256_cmp_ps(e, _mm256_setzero_ps(), _CMP_GE_OQ);
        w[i / 64] |= (uint64_t)(uint32_t)_mm256_movemask_ps(ge) << (i % 64);
        l1 = _mm256_add_ps(l1, _mm256_andnot_ps(sign, e));
        rr = _mm256_fmadd_ps(e, e, rr);
        sc = _mm256_add_ps(sc, _mm256_xor_ps(vm, _mm256_andnot_ps(ge, sign)));
    }
    s->l1 = sum8(l1), s->rr = sum8(rr), s->sc = sum8(sc);
    return i;
}

__attribute__((target("avx2,fma"))) static uint32_t sizes_avx2(const float *x, const float *c, const float *m,
                                                               uint32_t dims, float inv, uint64_t *hi, uint64_t *lo, Sums2 *s) {
    __m256 ve = _mm256_setzero_ps(), vv = ve, vc = ve;
    __m256i ones = _mm256_setzero_si256();
    const __m256i top = _mm256_set1_epi32(7);
    uint32_t i = 0;
    for (; i + 8 <= dims; i += 8) {
        __m256 e = _mm256_sub_ps(_mm256_loadu_ps(x + i), _mm256_loadu_ps(c + i));
        __m256 f = _mm256_fmadd_ps(e, _mm256_set1_ps(inv), _mm256_set1_ps(4));
        __m256i t = _mm256_min_epi32(_mm256_cvttps_epi32(_mm256_max_ps(f, _mm256_setzero_ps())), top);
        __m256i below = _mm256_castps_si256(_mm256_cmp_ps(e, _mm256_setzero_ps(), _CMP_LT_OQ));
        t = _mm256_min_epi32(t, _mm256_sub_epi32(top, _mm256_and_si256(below, _mm256_set1_epi32(4))));
        __m256 v = _mm256_sub_ps(_mm256_cvtepi32_ps(t), _mm256_set1_ps(3.5f));
        hi[i / 64] |= (uint64_t)(uint32_t)_mm256_movemask_ps(_mm256_castsi256_ps(_mm256_slli_epi32(t, 30))) << (i % 64);
        lo[i / 64] |= (uint64_t)(uint32_t)_mm256_movemask_ps(_mm256_castsi256_ps(_mm256_slli_epi32(t, 31))) << (i % 64);
        ones = _mm256_add_epi32(ones, t);
        ve = _mm256_fmadd_ps(v, e, ve);
        vv = _mm256_fmadd_ps(v, v, vv);
        vc = _mm256_fmadd_ps(v, _mm256_loadu_ps(m + i), vc);
    }
    uint32_t o[8];
    _mm256_storeu_si256((__m256i *)(void *)o, ones);
    for (int k = 0; k < 8; k++) s->ones += o[k];
    s->ve = sum8(ve), s->vv = sum8(vv), s->vc = sum8(vc);
    return i;
}
#endif

/* The numbers of a code v with these sums, m = the centroid from where q is
 * measured, too. (e·m is in |x|² / 2 = |m|² / 2 + e·m + |e|² / 2 and in the
 * estimate of e·q, and cancels.) */
static BitNum numbers(float rr, float ve, float vv, float vc, float mm, float per, uint32_t ones) {
    BitNum n = {0, (mm + rr) / 2, 0, (float)ones}; /* (x = c) */
    if (rr > 0 && ve > 0) {
        float a = rr / ve, across = vv - ve * ve / rr;
        n.a = a;
        n.b += a * vc;
        n.err = a * sqrtf((across > 0 ? across : 0) * per);
    }
    return n;
}

float bits_code(const float *x, const float *c, const float *m, float mm, uint32_t dims, void *out, void *out2) {
    size_t words = words_of(dims);
    uint64_t w[3 * words];
    memset(w, 0, sizeof w);
    uint64_t *hi = w + words, *lo = hi + words;
    Sums s = {0};
    Sums2 z = {0};
    uint32_t at = 0;
#ifdef HAVE_X86
    const int isa = __builtin_cpu_supports("avx512f") ? 2 : __builtin_cpu_supports("avx2") && __builtin_cpu_supports("fma");
    if (isa) at = isa == 2 ? sums_avx512(x, c, m, dims, w, &s) : sums_avx2(x, c, m, dims, w, &s);
#endif
    sums_from(x, c, m, at, dims, w, &s);
    /* the best step of 8 equal ones for normally distributed values */
    const float inv = s.rr > 0 ? 1 / (0.586f * sqrtf(s.rr / (float)dims)) : 0, per = 1 / (float)(dims - 1);
    at = 0;
#ifdef HAVE_X86
    if (isa) at = isa == 2 ? sizes_avx512(x, c, m, dims, inv, hi, lo, &z) : sizes_avx2(x, c, m, dims, inv, hi, lo, &z);
#endif
    sizes_from(x, c, m, at, dims, inv, hi, lo, &z);
    uint32_t ones = 0;
    for (size_t i = 0; i < words; i++) ones += (uint32_t)__builtin_popcountll(w[i]);
    BitNum n = numbers(s.rr, s.l1, (float)dims, s.sc, mm, per, ones);
    BitNum n2 = numbers(s.rr, z.ve, z.vv, z.vc, mm, per, z.ones);
    memcpy(out, w, 8 * words);
    memcpy((char *)out + 8 * words, &n, sizeof n);
    memcpy(out2, hi, 16 * words);
    memcpy((char *)out2 + 16 * words, &n2, sizeof n2);
    return sqrtf(s.rr);
}

/* ---- queries ---- */

/* q in nb bits per dimension: value = step · (u − half), half = (2^nb − 1) / 2.
 * A few large values are cut off (at cut times the usual size), as a
 * larger step would cost more on all others. Returns what is lost. */
static double planes_plain(const float *q, uint32_t dims, int nb, double cut, size_t pad, uint64_t *plane, double *step,
                           double *sum) {
    double ss = 0, top = 0;
    for (uint32_t i = 0; i < dims; i++) {
        double x = fabs((double)q[i]);
        ss += x * x;
        if (x > top) top = x;
    }
    cut *= sqrt(ss / dims);
    if (top < cut) cut = top;
    double half = ((1 << nb) - 1) / 2.0, lost = 0, st = cut > 0 ? cut / half : 1, total = 0;
    *step = st;
    /* 64 dimensions at a time: their levels as bytes, then each plane's
     * word 8 bytes at a time (bit p of 8 bytes gathered by one multiply) */
    for (uint32_t w0 = 0; w0 < dims; w0 += 64) {
        uint32_t n = dims - w0 < 64 ? dims - w0 : 64;
        uint8_t u8[64] = {0};
        for (uint32_t i = 0; i < n; i++) {
            double qi = q[w0 + i], x = qi / st + half + 0.5;
            int u = x < 0 ? 0 : x >= 2 * half + 1 ? (int)(2 * half) : (int)x;
            double back = (u - half) * st;
            lost += (back - qi) * (back - qi);
            total += back;
            u8[i] = (uint8_t)u;
        }
        for (int p = 0; p < nb; p++) {
            uint64_t word = 0;
            for (int j = 0; j < 8; j++) {
                uint64_t x;
                memcpy(&x, u8 + 8 * j, 8);
                word |= (((x >> p) & 0x0101010101010101ULL) * 0x0102040810204080ULL >> 56) << (8 * j);
            }
            plane[(size_t)p * pad + w0 / 64] |= word;
        }
    }
    *sum = total;
    return lost;
}

#ifdef HAVE_X86
/* planes_plain, 4 dimensions at a time, in doubles as there: the sums over
 * the dimensions add up in another order, so the step and the two sums
 * differ in their last bits (which their floats show once in some 1e8
 * queries) and a level where a number falls on a boundary to as many
 * digits. A plane's 64 bits: one bit of each of 64 bytes, by two movemasks.
 * (Measured for 384 dimensions, both sets of planes of a query: 15,600
 * cycles plain, 4,500 so; a search of 60,000 rows takes 170,000.) */
__attribute__((target("avx2"))) static double planes_avx2(const float *q, uint32_t dims, int nb, double cut, size_t pad,
                                                          uint64_t *plane, double *step, double *sum) {
    const __m256d sign = _mm256_set1_pd(-0.0);
    __m256d ss4 = _mm256_setzero_pd(), top4 = ss4;
    double ss = 0, top = 0;
    uint32_t i = 0;
    for (; i + 4 <= dims; i += 4) {
        const __m256d x = _mm256_andnot_pd(sign, _mm256_cvtps_pd(_mm_loadu_ps(q + i)));
        ss4 = _mm256_add_pd(ss4, _mm256_mul_pd(x, x));
        top4 = _mm256_max_pd(top4, x);
    }
    _Alignas(32) double t[4];
    _mm256_store_pd(t, ss4);
    ss = t[0] + t[1] + t[2] + t[3];
    _mm256_store_pd(t, top4);
    for (int k = 0; k < 4; k++) top = t[k] > top ? t[k] : top;
    for (; i < dims; i++) {
        const double x = fabs((double)q[i]);
        ss += x * x;
        if (x > top) top = x;
    }
    cut *= sqrt(ss / dims);
    if (top < cut) cut = top;
    const double half = ((1 << nb) - 1) / 2.0, st = cut > 0 ? cut / half : 1;
    *step = st;
    const __m256d vst = _mm256_set1_pd(st), vhalf = _mm256_set1_pd(half), v05 = _mm256_set1_pd(0.5), most = _mm256_set1_pd(2 * half),
                  none = _mm256_setzero_pd();
    __m256d lost4 = none, total4 = none;
    double lost = 0, total = 0;
    for (uint32_t w0 = 0; w0 < dims; w0 += 64) {
        const uint32_t n = dims - w0 < 64 ? dims - w0 : 64;
        _Alignas(32) uint8_t u8[64] = {0};
        uint32_t k = 0;
        for (; k + 4 <= n; k += 4) {
            const __m256d qd = _mm256_cvtps_pd(_mm_loadu_ps(q + w0 + k));
            __m256d x = _mm256_add_pd(_mm256_add_pd(_mm256_div_pd(qd, vst), vhalf), v05);
            x = _mm256_min_pd(_mm256_max_pd(x, none), most); /* (as planes_plain's two ends; the cut-off takes the rest) */
            const __m128i u = _mm256_cvttpd_epi32(x);
            const __m256d back = _mm256_mul_pd(_mm256_sub_pd(_mm256_cvtepi32_pd(u), vhalf), vst), d = _mm256_sub_pd(back, qd);
            lost4 = _mm256_add_pd(lost4, _mm256_mul_pd(d, d));
            total4 = _mm256_add_pd(total4, back);
            const __m128i b16 = _mm_packus_epi32(u, u);
            const int four = _mm_cvtsi128_si32(_mm_packus_epi16(b16, b16));
            memcpy(u8 + k, &four, 4);
        }
        for (; k < n; k++) { /* (a number of dimensions that is no multiple of 4: as planes_plain) */
            const double qi = q[w0 + k], x = qi / st + half + 0.5;
            const int u = x < 0 ? 0 : x >= 2 * half + 1 ? (int)(2 * half) : (int)x;
            const double back = (u - half) * st;
            lost += (back - qi) * (back - qi);
            total += back;
            u8[k] = (uint8_t)u;
        }
        const __m256i lo = _mm256_load_si256((const void *)u8), hi = _mm256_load_si256((const void *)(u8 + 32));
        for (int p = 0; p < nb; p++) {
            const __m128i by = _mm_cvtsi32_si128(7 - p); /* (bit p of every byte to its top) */
            const uint64_t word = (uint64_t)(uint32_t)_mm256_movemask_epi8(_mm256_sll_epi16(lo, by)) |
                                  (uint64_t)(uint32_t)_mm256_movemask_epi8(_mm256_sll_epi16(hi, by)) << 32;
            plane[(size_t)p * pad + w0 / 64] |= word;
        }
    }
    _mm256_store_pd(t, lost4);
    lost += t[0] + t[1] + t[2] + t[3];
    _mm256_store_pd(t, total4);
    *sum = total + t[0] + t[1] + t[2] + t[3];
    return lost;
}
#endif

/* MINIDB_IVF_QPLANES=plain: the query's planes one dimension at a time, as
 * before; otherwise with AVX2 where the processor has it. */
static bool planes_fast(void) {
    static int fast = -1; /* (the same for every thread) */
    int f = __atomic_load_n(&fast, __ATOMIC_RELAXED);
    if (f < 0) {
        const char *env = getenv("MINIDB_IVF_QPLANES");
        f = 0;
#ifdef HAVE_X86
        f = !(env && strcmp(env, "plain") == 0) && __builtin_cpu_supports("avx2");
#else
        (void)env;
#endif
        __atomic_store_n(&fast, f, __ATOMIC_RELAXED);
    }
    return f;
}

double bits_planes(int way, const float *q, uint32_t dims, int nb, double cut, size_t pad, uint64_t *plane, double *step,
                   double *sum) {
#ifdef HAVE_X86
    if (way > 0 && __builtin_cpu_supports("avx2")) return planes_avx2(q, dims, nb, cut, pad, plane, step, sum);
#endif
    (void)way;
    return planes_plain(q, dims, nb, cut, pad, plane, step, sum);
}

static double planes(const float *q, uint32_t dims, int nb, double cut, size_t pad, uint64_t *plane, double *step, double *sum) {
    return bits_planes(planes_fast(), q, dims, nb, cut, pad, plane, step, sum);
}

void bits_query(BitQuery *b, const float *q, uint32_t dims, Arena *a) {
    b->dims = dims;
    b->words = (uint32_t)words_of(dims);
    b->stride = bits_stride(dims);
    b->stride2 = bits_stride2(dims);
    b->pad = ((size_t)b->words + 7) / 8 * 8;
    char *mem = arena_alloc(a, 10 * b->pad * 8 + 64);
    b->plane = (uint64_t *)(void *)(mem + (64 - (uintptr_t)mem % 64) % 64);
    b->plane2 = b->plane + 4 * b->pad;
    double step, sum;
    /* (|q − c| · √(1 − ip²) / ip is what a code gets wrong, ip = its
     * cosine with e, about 0.8 and 0.98) */
    b->round = (float)(planes(q, dims, 4, 4, b->pad, b->plane, &step, &sum) / 0.36);
    b->step = (float)step;
    b->zero = (float)-sum; /* s·q = 2 · (its sum over the + signs) − Σ q */
    b->round2 = (float)(planes(q, dims, 6, 5, b->pad, b->plane2, &step, &sum) / 0.038);
    b->step2 = (float)step;
    b->zero2 = (float)(-3.5 * sum);
}

static inline float estimate(const BitQuery *b, uint32_t u, const BitNum *n, float base) {
    return base + n->b - n->a * (b->step * (2.0f * (float)u - 15.0f * n->ones) + b->zero);
}
static inline float estimate2(const BitQuery *b, uint32_t u, const BitNum *n, float base) {
    return base + n->b - n->a * (b->step2 * ((float)u - 31.5f * n->ones) + b->zero2);
}

static inline __attribute__((always_inline)) uint32_t weighted(const uint8_t *code, const uint64_t *plane, uint32_t words,
                                                               size_t pad, int nb) {
    uint32_t u = 0;
    for (uint32_t w = 0; w < words; w++) {
        uint64_t x;
        memcpy(&x, code + 8 * (size_t)w, 8);
        for (int p = 0; p < nb; p++) u += (uint32_t)__builtin_popcountll(x & plane[(size_t)p * pad + w]) << p;
    }
    return u;
}

typedef struct Bound {
    float base, slack, lim;
} Bound;

static inline __attribute__((always_inline)) uint32_t scan_words(const BitQuery *b, const uint8_t *codes, uint32_t n,
                                                                 Bound g, uint32_t *out, float *est, float *low) {
    uint32_t o = 0;
    for (uint32_t i = 0; i < n; i++, codes += b->stride) {
        BitNum m;
        memcpy(&m, codes + 8 * (size_t)b->words, sizeof m);
        float d = estimate(b, weighted(codes, b->plane, b->words, b->pad, 4), &m, g.base), l = d - g.slack * m.err;
        out[o] = i, est[o] = d, low[o] = l;
        o += l <= g.lim;
    }
    return o;
}

static inline __attribute__((always_inline)) uint32_t refine_words(const BitQuery *b, const uint8_t *code,
                                                                   const uint8_t *code2) {
    return 4 * weighted(code, b->plane2, b->words, b->pad, 6) + 2 * weighted(code2, b->plane2, b->words, b->pad, 6) +
           weighted(code2 + 8 * (size_t)b->words, b->plane2, b->words, b->pad, 6);
}

#ifdef HAVE_X86
__attribute__((target("popcnt"))) static uint32_t scan_popcnt(const BitQuery *b, const uint8_t *codes, uint32_t n, Bound g,
                                                              uint32_t *out, float *est, float *low) {
    return scan_words(b, codes, n, g, out, est, low);
}
__attribute__((target("popcnt"))) static uint32_t refine_popcnt(const BitQuery *b, const uint8_t *code,
                                                                const uint8_t *code2) {
    return refine_words(b, code, code2);
}

/* Σ over the planes of 2^p · the bits of x in plane p, per 64-bit lane. */
#define VP __attribute__((target("avx512f,avx512vpopcntdq")))
VP static inline __m512i lanes(__m512i x, const uint64_t *plane, size_t pad, int nb) {
    __m512i v = _mm512_popcnt_epi64(_mm512_and_si512(x, _mm512_load_si512(plane + (size_t)(nb - 1) * pad)));
    for (int p = nb - 2; p >= 0; p--) {
        v = _mm512_add_epi64(_mm512_add_epi64(v, v),
                             _mm512_popcnt_epi64(_mm512_and_si512(x, _mm512_load_si512(plane + (size_t)p * pad))));
    }
    return v;
}
VP static inline __m512i load_words(const uint8_t *code, uint32_t left) {
    return _mm512_maskz_loadu_epi64(left >= 8 ? 0xff : (__mmask8)((1u << left) - 1), code);
}

/* Codes are read this many lines ahead: these scans of short arrays all
 * over memory are over before the processor's own prefetching has caught
 * up (the scan alone: 88 -> 44 µs for 3300 rows). */
enum { AHEAD = 20 * 64 };

#define VP8 __attribute__((target("avx512f,avx512vpopcntdq,avx512dq,avx512vl")))
/* The sums of 8 vectors' 8 lanes each, in lane r for vector r. */
VP8 static inline __m512i sum8x8(const __m512i v[8]) {
    __m512i t0 = _mm512_add_epi64(_mm512_unpacklo_epi64(v[0], v[1]), _mm512_unpackhi_epi64(v[0], v[1]));
    __m512i t1 = _mm512_add_epi64(_mm512_unpacklo_epi64(v[2], v[3]), _mm512_unpackhi_epi64(v[2], v[3]));
    __m512i t2 = _mm512_add_epi64(_mm512_unpacklo_epi64(v[4], v[5]), _mm512_unpackhi_epi64(v[4], v[5]));
    __m512i t3 = _mm512_add_epi64(_mm512_unpacklo_epi64(v[6], v[7]), _mm512_unpackhi_epi64(v[6], v[7]));
    /* each 128-bit block of t_k: [v_2k's pair sum, v_2k+1's pair sum] */
    __m512i u0 = _mm512_add_epi64(_mm512_shuffle_i64x2(t0, t1, _MM_SHUFFLE(2, 0, 2, 0)),
                                  _mm512_shuffle_i64x2(t0, t1, _MM_SHUFFLE(3, 1, 3, 1)));
    __m512i u1 = _mm512_add_epi64(_mm512_shuffle_i64x2(t2, t3, _MM_SHUFFLE(2, 0, 2, 0)),
                                  _mm512_shuffle_i64x2(t2, t3, _MM_SHUFFLE(3, 1, 3, 1)));
    /* u0: [v0 v1 | v0 v1 | v2 v3 | v2 v3] partial sums (blocks), likewise u1 */
    __m512i x = _mm512_add_epi64(_mm512_shuffle_i64x2(u0, u1, _MM_SHUFFLE(2, 0, 2, 0)),
                                 _mm512_shuffle_i64x2(u0, u1, _MM_SHUFFLE(3, 1, 3, 1)));
    return x; /* [v0 v1 | v2 v3 | v4 v5 | v6 v7] */
}

/* scan_vpopcnt for codes of at most 8 words: 8 rows at a time, their sums
 * found together and their estimates in vectors (the same operations as
 * estimate(), so the same numbers). */
VP8 static uint32_t scan8(const BitQuery *b, const uint8_t *codes, uint32_t n, Bound g, uint32_t *out, float *est,
                          float *low) {
    const __mmask8 wm = (__mmask8)((1u << b->words) - 1);
    const __m512i p0 = _mm512_load_si512(b->plane), p1 = _mm512_load_si512(b->plane + b->pad),
                  p2 = _mm512_load_si512(b->plane + 2 * b->pad), p3 = _mm512_load_si512(b->plane + 3 * b->pad);
    const size_t st = b->stride, at = 8 * (size_t)b->words;
    const __m256 two = _mm256_set1_ps(2.0f), fifteen = _mm256_set1_ps(15.0f), step = _mm256_set1_ps(b->step),
                 zero = _mm256_set1_ps(b->zero), base = _mm256_set1_ps(g.base), slack = _mm256_set1_ps(g.slack),
                 lim = _mm256_set1_ps(g.lim);
    uint32_t o = 0, i = 0;
    for (; i + 8 <= n; i += 8, codes += 8 * st) {
        __m512i v[8];
        for (int r = 0; r < 8; r++) {
            const uint8_t *c = codes + (size_t)r * st;
            _mm_prefetch((const char *)c + AHEAD, _MM_HINT_T0);
            __m512i x = _mm512_maskz_loadu_epi64(wm, c);
            __m512i s = _mm512_popcnt_epi64(_mm512_and_si512(x, p3));
            s = _mm512_add_epi64(_mm512_add_epi64(s, s), _mm512_popcnt_epi64(_mm512_and_si512(x, p2)));
            s = _mm512_add_epi64(_mm512_add_epi64(s, s), _mm512_popcnt_epi64(_mm512_and_si512(x, p1)));
            v[r] = _mm512_add_epi64(_mm512_add_epi64(s, s), _mm512_popcnt_epi64(_mm512_and_si512(x, p0)));
        }
        __m256 u = _mm512_cvtepi64_ps(sum8x8(v));
        /* the rows' BitNums (a, b, err, ones) transposed into 4 vectors */
        __m256 r04 = _mm256_insertf128_ps(_mm256_castps128_ps256(_mm_loadu_ps((const float *)(const void *)(codes + at))),
                                          _mm_loadu_ps((const float *)(const void *)(codes + 4 * st + at)), 1);
        __m256 r15 = _mm256_insertf128_ps(_mm256_castps128_ps256(_mm_loadu_ps((const float *)(const void *)(codes + st + at))),
                                          _mm_loadu_ps((const float *)(const void *)(codes + 5 * st + at)), 1);
        __m256 r26 = _mm256_insertf128_ps(_mm256_castps128_ps256(_mm_loadu_ps((const float *)(const void *)(codes + 2 * st + at))),
                                          _mm_loadu_ps((const float *)(const void *)(codes + 6 * st + at)), 1);
        __m256 r37 = _mm256_insertf128_ps(_mm256_castps128_ps256(_mm_loadu_ps((const float *)(const void *)(codes + 3 * st + at))),
                                          _mm_loadu_ps((const float *)(const void *)(codes + 7 * st + at)), 1);
        __m256 t01l = _mm256_unpacklo_ps(r04, r15), t01h = _mm256_unpackhi_ps(r04, r15); /* a0 a1 b0 b1 | a4 a5 b4 b5 */
        __m256 t23l = _mm256_unpacklo_ps(r26, r37), t23h = _mm256_unpackhi_ps(r26, r37);
        __m256 na = _mm256_castpd_ps(_mm256_unpacklo_pd(_mm256_castps_pd(t01l), _mm256_castps_pd(t23l)));
        __m256 nb = _mm256_castpd_ps(_mm256_unpackhi_pd(_mm256_castps_pd(t01l), _mm256_castps_pd(t23l)));
        __m256 ne = _mm256_castpd_ps(_mm256_unpacklo_pd(_mm256_castps_pd(t01h), _mm256_castps_pd(t23h)));
        __m256 no = _mm256_castpd_ps(_mm256_unpackhi_pd(_mm256_castps_pd(t01h), _mm256_castps_pd(t23h)));
        __m256 t = _mm256_sub_ps(_mm256_mul_ps(two, u), _mm256_mul_ps(fifteen, no));
        t = _mm256_add_ps(_mm256_mul_ps(step, t), zero);
        __m256 d = _mm256_sub_ps(_mm256_add_ps(base, nb), _mm256_mul_ps(na, t));
        __m256 l = _mm256_sub_ps(d, _mm256_mul_ps(slack, ne));
        __mmask8 keep = _mm256_cmp_ps_mask(l, lim, _CMP_LE_OQ);
        _mm256_mask_compressstoreu_epi32(out + o, keep, _mm256_add_epi32(_mm256_set1_epi32((int)i), _mm256_setr_epi32(0, 1, 2, 3, 4, 5, 6, 7)));
        _mm256_mask_compressstoreu_ps(est + o, keep, d);
        _mm256_mask_compressstoreu_ps(low + o, keep, l);
        o += (uint32_t)__builtin_popcount(keep);
    }
    for (; i < n; i++, codes += st) {
        __m512i u = lanes(load_words(codes, b->words), b->plane, b->pad, 4);
        BitNum m;
        memcpy(&m, codes + at, sizeof m);
        float d = estimate(b, (uint32_t)_mm512_reduce_add_epi64(u), &m, g.base), l = d - g.slack * m.err;
        out[o] = i, est[o] = d, low[o] = l;
        o += l <= g.lim;
    }
    return o;
}

VP static uint32_t scan_vpopcnt(const BitQuery *b, const uint8_t *codes, uint32_t n, Bound g, uint32_t *out, float *est,
                                float *low) {
    uint32_t o = 0;
    for (uint32_t i = 0; i < n; i++, codes += b->stride) {
        _mm_prefetch((const char *)codes + AHEAD, _MM_HINT_T0);
        __m512i u = _mm512_setzero_si512();
        for (uint32_t w = 0; w < b->words; w += 8)
            u = _mm512_add_epi64(u, lanes(load_words(codes + 8 * (size_t)w, b->words - w), b->plane + w, b->pad, 4));
        BitNum m;
        memcpy(&m, codes + 8 * (size_t)b->words, sizeof m);
        float d = estimate(b, (uint32_t)_mm512_reduce_add_epi64(u), &m, g.base), l = d - g.slack * m.err;
        out[o] = i, est[o] = d, low[o] = l;
        o += l <= g.lim;
    }
    return o;
}

VP static uint32_t refine_vpopcnt(const BitQuery *b, const uint8_t *code, const uint8_t *code2) {
    __m512i u = _mm512_setzero_si512();
    for (uint32_t w = 0; w < b->words; w += 8) {
        uint32_t left = b->words - w;
        const uint64_t *p = b->plane2 + w;
        __m512i s = lanes(load_words(code + 8 * (size_t)w, left), p, b->pad, 6);
        __m512i h = lanes(load_words(code2 + 8 * (size_t)w, left), p, b->pad, 6);
        __m512i l = lanes(load_words(code2 + 8 * ((size_t)b->words + w), left), p, b->pad, 6);
        h = _mm512_add_epi64(h, _mm512_add_epi64(s, s));
        u = _mm512_add_epi64(u, _mm512_add_epi64(l, _mm512_add_epi64(h, h)));
    }
    return (uint32_t)_mm512_reduce_add_epi64(u);
}
#endif

uint32_t bits_scan(const BitQuery *b, const uint8_t *codes, uint32_t n, float base, float slack, float lim, uint32_t *out,
                   float *est, float *low) {
    Bound g = {base, slack, lim};
#ifdef HAVE_X86
    if (__builtin_cpu_supports("avx512vpopcntdq")) {
        /* (8 rows at a time: 25 instead of 34 cycles a row, measured
         * alternating with the row by row kernel in one process) */
        if (b->words <= 8 && __builtin_cpu_supports("avx512dq") && __builtin_cpu_supports("avx512vl"))
            return scan8(b, codes, n, g, out, est, low);
        return scan_vpopcnt(b, codes, n, g, out, est, low);
    }
    if (__builtin_cpu_supports("popcnt")) return scan_popcnt(b, codes, n, g, out, est, low);
#endif
    return scan_words(b, codes, n, g, out, est, low);
}

float bits_refine(const BitQuery *b, const uint8_t *code, const uint8_t *code2, float base, float *err) {
    BitNum n;
    memcpy(&n, code2 + 16 * (size_t)b->words, sizeof n);
    *err = n.err;
#ifdef HAVE_X86
    if (__builtin_cpu_supports("avx512vpopcntdq")) return estimate2(b, refine_vpopcnt(b, code, code2), &n, base);
    if (__builtin_cpu_supports("popcnt")) return estimate2(b, refine_popcnt(b, code, code2), &n, base);
#endif
    return estimate2(b, refine_words(b, code, code2), &n, base);
}
