#include "ivf_bits.h"

#include <math.h>
#include <string.h>

#if defined(__x86_64__)
#define HAVE_X86 1
#include <immintrin.h>
#endif

enum { MIN_DIMS = 64 };

size_t bits_stride(uint32_t dims) {
    if (dims < MIN_DIMS) return 0;
    return ((size_t)dims + 63) / 64 * 8 + sizeof(BitNum);
}

/* ---- coding ---- */

typedef struct Sums {
    double l1, rr, ec, sc, xx; /* Σ|e|, |e|², e·c, s·c, |x|² */
    uint32_t ones;
} Sums;

static void sums_from(const float *x, const float *c, uint32_t i, uint32_t dims, uint64_t *w, Sums *s) {
    for (; i < dims; i++) {
        float e = x[i] - c[i];
        bool plus = e >= 0;
        w[i / 64] |= (uint64_t)plus << (i % 64);
        s->ones += plus;
        s->l1 += plus ? e : -e;
        s->rr += (double)e * e;
        s->ec += (double)e * c[i];
        s->sc += plus ? c[i] : -c[i];
        s->xx += (double)x[i] * x[i];
    }
}

#ifdef HAVE_X86
__attribute__((target("avx512f"))) static uint32_t sums_avx512(const float *x, const float *c, uint32_t dims,
                                                               uint64_t *w, Sums *s) {
    __m512 l1 = _mm512_setzero_ps(), rr = l1, ec = l1, sc = l1, xx = l1;
    uint32_t i = 0;
    for (; i + 16 <= dims; i += 16) {
        __m512 vx = _mm512_loadu_ps(x + i), vc = _mm512_loadu_ps(c + i), e = _mm512_sub_ps(vx, vc);
        __mmask16 plus = _mm512_cmp_ps_mask(e, _mm512_setzero_ps(), _CMP_GE_OQ);
        w[i / 64] |= (uint64_t)plus << (i % 64);
        s->ones += (uint32_t)__builtin_popcount(plus);
        l1 = _mm512_add_ps(l1, _mm512_abs_ps(e));
        rr = _mm512_fmadd_ps(e, e, rr);
        ec = _mm512_fmadd_ps(e, vc, ec);
        sc = _mm512_mask_add_ps(_mm512_sub_ps(sc, vc), plus, sc, vc);
        xx = _mm512_fmadd_ps(vx, vx, xx);
    }
    s->l1 = _mm512_reduce_add_ps(l1), s->rr = _mm512_reduce_add_ps(rr), s->ec = _mm512_reduce_add_ps(ec);
    s->sc = _mm512_reduce_add_ps(sc), s->xx = _mm512_reduce_add_ps(xx);
    return i;
}

__attribute__((target("avx2,fma"))) static double sum8(__m256 v) {
    __m128 h = _mm_add_ps(_mm256_castps256_ps128(v), _mm256_extractf128_ps(v, 1));
    h = _mm_add_ps(h, _mm_movehl_ps(h, h));
    return _mm_cvtss_f32(_mm_add_ss(h, _mm_shuffle_ps(h, h, 1)));
}

__attribute__((target("avx2,fma"))) static uint32_t sums_avx2(const float *x, const float *c, uint32_t dims, uint64_t *w,
                                                              Sums *s) {
    __m256 l1 = _mm256_setzero_ps(), rr = l1, ec = l1, sc = l1, xx = l1;
    const __m256 sign = _mm256_set1_ps(-0.0f);
    uint32_t i = 0;
    for (; i + 8 <= dims; i += 8) {
        __m256 vx = _mm256_loadu_ps(x + i), vc = _mm256_loadu_ps(c + i), e = _mm256_sub_ps(vx, vc);
        __m256 ge = _mm256_cmp_ps(e, _mm256_setzero_ps(), _CMP_GE_OQ);
        uint32_t plus = (uint32_t)_mm256_movemask_ps(ge);
        w[i / 64] |= (uint64_t)plus << (i % 64);
        s->ones += (uint32_t)__builtin_popcount(plus);
        l1 = _mm256_add_ps(l1, _mm256_andnot_ps(sign, e));
        rr = _mm256_fmadd_ps(e, e, rr);
        ec = _mm256_fmadd_ps(e, vc, ec);
        sc = _mm256_add_ps(sc, _mm256_xor_ps(vc, _mm256_andnot_ps(ge, sign)));
        xx = _mm256_fmadd_ps(vx, vx, xx);
    }
    s->l1 = sum8(l1), s->rr = sum8(rr), s->ec = sum8(ec), s->sc = sum8(sc), s->xx = sum8(xx);
    return i;
}
#endif

void bits_code(const float *x, const float *c, uint32_t dims, void *out) {
    size_t words = ((size_t)dims + 63) / 64;
    uint64_t w[words];
    memset(w, 0, sizeof w);
    Sums s = {0};
    uint32_t at = 0;
#ifdef HAVE_X86
    if (__builtin_cpu_supports("avx512f")) at = sums_avx512(x, c, dims, w, &s);
    else if (__builtin_cpu_supports("avx2") && __builtin_cpu_supports("fma")) at = sums_avx2(x, c, dims, w, &s);
#endif
    sums_from(x, c, at, dims, w, &s);
    BitNum n = {0, (float)(s.xx / 2), 0, (float)s.ones};
    if (s.l1 > 0 && s.rr > 0) {
        double ip = s.l1 / sqrt(s.rr * dims), a = s.rr / s.l1;
        if (ip > 1) ip = 1;
        n.a = (float)a;
        n.b = (float)(s.xx / 2 - s.ec + a * s.sc);
        n.err = (float)(sqrt(s.rr) / ip * sqrt((1 - ip * ip) / (dims - 1)));
    }
    memcpy(out, w, 8 * words);
    memcpy((char *)out + 8 * words, &n, sizeof n);
}

/* ---- queries ---- */

void bits_query(BitQuery *b, const float *q, uint32_t dims, Arena *a) {
    b->words = (dims + 63) / 64;
    b->stride = bits_stride(dims);
    size_t pad = ((size_t)b->words + 7) / 8 * 8;
    char *mem = arena_alloc(a, 4 * pad * 8 + 64);
    b->plane = (uint64_t *)(void *)(mem + (64 - (uintptr_t)mem % 64) % 64);
    double ss = 0, top = 0;
    for (uint32_t i = 0; i < dims; i++) {
        double x = fabs((double)q[i]);
        ss += x * x;
        if (x > top) top = x;
    }
    /* values from −7.5 to 7.5 steps; a few large ones are cut off, as a
     * larger step would cost more on all others */
    double cut = 4 * sqrt(ss / dims);
    if (top < cut) cut = top;
    double step = cut > 0 ? cut / 7.5 : 1, lost = 0;
    int64_t sum = 0;
    for (uint32_t i = 0; i < dims; i++) {
        double x = q[i] / step + 7.5;
        int u = x < 0 ? 0 : x > 15 ? 15 : (int)(x + 0.5);
        if (u > 15) u = 15;
        double back = (u - 7.5) * step - q[i];
        lost += back * back;
        sum += u;
        for (int p = 0; p < 4; p++) b->plane[(size_t)p * pad + i / 64] |= (uint64_t)(u >> p & 1) << (i % 64);
    }
    /* s·q = Σ over + signs of 2·v − Σ v, v = step · (u − 7.5) */
    b->step = (float)step;
    b->zero = (float)(step * (7.5 * dims - (double)sum));
    /* (|q − c| √(1 − ip²) is what the signs get wrong, ip ≈ 0.8) */
    b->round2 = (float)(lost / 0.36);
}

static inline float estimate(const BitQuery *b, uint32_t u, const BitNum *n, float base) {
    float sq = b->step * (2.0f * (float)u - 15.0f * n->ones) + b->zero;
    return base + n->b - n->a * sq;
}

static uint32_t weighted(const BitQuery *b, const uint8_t *code) {
    size_t pad = ((size_t)b->words + 7) / 8 * 8;
    uint32_t u = 0;
    for (uint32_t w = 0; w < b->words; w++) {
        uint64_t x;
        memcpy(&x, code + 8 * (size_t)w, 8);
        for (int p = 0; p < 4; p++) u += (uint32_t)__builtin_popcountll(x & b->plane[(size_t)p * pad + w]) << p;
    }
    return u;
}

float bits_estimate(const BitQuery *b, const uint8_t *code, float base, float *err) {
    BitNum n;
    memcpy(&n, code + 8 * (size_t)b->words, sizeof n);
    *err = n.err;
    return estimate(b, weighted(b, code), &n, base);
}

static uint32_t scan_plain(const BitQuery *b, const uint8_t *codes, uint32_t n, float base, float slack, float lim,
                           uint32_t *out) {
    uint32_t o = 0;
    for (uint32_t i = 0; i < n; i++, codes += b->stride) {
        float err, d = bits_estimate(b, codes, base, &err);
        out[o] = i;
        o += d - slack * err <= lim;
    }
    return o;
}

#ifdef HAVE_X86
__attribute__((target("popcnt"))) static uint32_t scan_popcnt(const BitQuery *b, const uint8_t *codes, uint32_t n,
                                                              float base, float slack, float lim, uint32_t *out) {
    size_t pad = ((size_t)b->words + 7) / 8 * 8;
    uint32_t o = 0;
    for (uint32_t i = 0; i < n; i++, codes += b->stride) {
        uint64_t u0 = 0, u1 = 0, u2 = 0, u3 = 0;
        for (uint32_t w = 0; w < b->words; w++) {
            uint64_t x;
            memcpy(&x, codes + 8 * (size_t)w, 8);
            u0 += (uint64_t)__builtin_popcountll(x & b->plane[w]);
            u1 += (uint64_t)__builtin_popcountll(x & b->plane[pad + w]);
            u2 += (uint64_t)__builtin_popcountll(x & b->plane[2 * pad + w]);
            u3 += (uint64_t)__builtin_popcountll(x & b->plane[3 * pad + w]);
        }
        BitNum m;
        memcpy(&m, codes + 8 * (size_t)b->words, sizeof m);
        out[o] = i;
        o += estimate(b, (uint32_t)(u0 + 2 * u1 + 4 * u2 + 8 * u3), &m, base) - slack * m.err <= lim;
    }
    return o;
}

/* Up to 8 words: one register per row (the four numbers after the signs
 * may be in it too: the planes are 0 there). */
__attribute__((target("avx512f,avx512vpopcntdq"))) static uint32_t scan_vpopcnt(const BitQuery *b, const uint8_t *codes,
                                                                                uint32_t n, float base, float slack,
                                                                                float lim, uint32_t *out) {
    size_t pad = ((size_t)b->words + 7) / 8 * 8;
    uint32_t o = 0;
    for (uint32_t i = 0; i < n; i++, codes += b->stride) {
        __m512i u = _mm512_setzero_si512();
        for (uint32_t w = 0; w < b->words; w += 8) {
            uint32_t left = b->words - w;
            __m512i x = _mm512_maskz_loadu_epi64(left >= 8 ? 0xff : (__mmask8)((1u << left) - 1), codes + 8 * (size_t)w);
            const uint64_t *p = b->plane + w;
            __m512i v = _mm512_popcnt_epi64(_mm512_and_si512(x, _mm512_load_si512(p + 3 * pad)));
            v = _mm512_add_epi64(_mm512_add_epi64(v, v), _mm512_popcnt_epi64(_mm512_and_si512(x, _mm512_load_si512(p + 2 * pad))));
            v = _mm512_add_epi64(_mm512_add_epi64(v, v), _mm512_popcnt_epi64(_mm512_and_si512(x, _mm512_load_si512(p + pad))));
            v = _mm512_add_epi64(_mm512_add_epi64(v, v), _mm512_popcnt_epi64(_mm512_and_si512(x, _mm512_load_si512(p))));
            u = _mm512_add_epi64(u, v);
        }
        BitNum m;
        memcpy(&m, codes + 8 * (size_t)b->words, sizeof m);
        out[o] = i;
        o += estimate(b, (uint32_t)_mm512_reduce_add_epi64(u), &m, base) - slack * m.err <= lim;
    }
    return o;
}
#endif

uint32_t bits_scan(const BitQuery *b, const uint8_t *codes, uint32_t n, float base, float slack, float lim,
                   uint32_t *out) {
#ifdef HAVE_X86
    if (__builtin_cpu_supports("avx512vpopcntdq")) return scan_vpopcnt(b, codes, n, base, slack, lim, out);
    if (__builtin_cpu_supports("popcnt")) return scan_popcnt(b, codes, n, base, slack, lim, out);
#endif
    return scan_plain(b, codes, n, base, slack, lim, out);
}
