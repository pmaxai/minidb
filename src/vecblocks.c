/* A vector's text read four numbers at a time: see vecblocks.h. */
#include "vecblocks.h"

#include <stdint.h>
#include <string.h>

#include "methods.h"
#include "vector.h"

#if defined(__x86_64__)
#include <immintrin.h>

#define BLK __attribute__((target("avx512f,avx512bw,avx512dq,avx512vl,avx512vbmi,avx512vbmi2,avx512vpopcntdq,bmi,bmi2,lzcnt,popcnt")))

bool vecblocks_there(void) {
    static int there = -1;
    int v = __atomic_load_n(&there, __ATOMIC_RELAXED);
    if (v < 0) {
        v = __builtin_cpu_supports("avx512f") && __builtin_cpu_supports("avx512bw") && __builtin_cpu_supports("avx512dq") &&
            __builtin_cpu_supports("avx512vl") && __builtin_cpu_supports("avx512vbmi") && __builtin_cpu_supports("avx512vbmi2") &&
            __builtin_cpu_supports("avx512vpopcntdq") && __builtin_cpu_supports("bmi") && __builtin_cpu_supports("bmi2") &&
            __builtin_cpu_supports("popcnt");
        __atomic_store_n(&there, v, __ATOMIC_RELAXED);
    }
    return v;
}

static const uint8_t IOTA[64] = {0,  1,  2,  3,  4,  5,  6,  7,  8,  9,  10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21,
                                 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32, 33, 34, 35, 36, 37, 38, 39, 40, 41, 42, 43,
                                 44, 45, 46, 47, 48, 49, 50, 51, 52, 53, 54, 55, 56, 57, 58, 59, 60, 61, 62, 63};

/* The first n bytes of 64. */
static inline uint64_t first(size_t n) { return n >= 64 ? ~(uint64_t)0 : ((uint64_t)1 << n) - 1; }

BLK size_t vecblocks_count(const char *s, size_t n) {
    const __m512i comma = _mm512_set1_epi8(',');
    size_t c = 1;
    for (size_t i = 0; i < n; i += 64) {
        const __mmask64 have = first(n - i);
        c += (size_t)_mm_popcnt_u64(_mm512_mask_cmpeq_epi8_mask(have, _mm512_maskz_loadu_epi8(have, (const void *)(s + i)), comma));
    }
    return c;
}

/* The places of the commas of s[from .. to), as places in s, into at (room
 * for 64 more than there are), 64 bytes at a time; returns how many. */
BLK static size_t commas(const char *s, size_t from, size_t to, uint32_t *at) {
    const __m512i comma = _mm512_set1_epi8(','), iota = _mm512_loadu_si512((const void *)IOTA);
    size_t c = 0;
    for (size_t i = from; i < to; i += 64) {
        const __mmask64 have = first(to - i);
        const __mmask64 m = _mm512_mask_cmpeq_epi8_mask(have, _mm512_maskz_loadu_epi8(have, (const void *)(s + i)), comma);
        const __m512i pos = _mm512_maskz_compress_epi8(m, iota);
        const size_t k = (size_t)_mm_popcnt_u64(m);
        const __m512i base = _mm512_set1_epi32((int)i);
        /* sixteen without asking how many there are (as a rule there are fewer) */
        _mm512_storeu_si512((void *)(at + c), _mm512_add_epi32(_mm512_cvtepu8_epi32(_mm512_castsi512_si128(pos)), base));
        if (k > 16) {
            _mm512_storeu_si512((void *)(at + c + 16), _mm512_add_epi32(_mm512_cvtepu8_epi32(_mm512_extracti32x4_epi32(pos, 1)), base));
            _mm512_storeu_si512((void *)(at + c + 32), _mm512_add_epi32(_mm512_cvtepu8_epi32(_mm512_extracti32x4_epi32(pos, 2)), base));
            _mm512_storeu_si512((void *)(at + c + 48), _mm512_add_epi32(_mm512_cvtepu8_epi32(_mm512_extracti32x4_epi32(pos, 3)), base));
        }
        c += k;
    }
    return c;
}

static const double P10[16] = {1, 1e1, 1e2, 1e3, 1e4, 1e5, 1e6, 1e7, 1e8, 1e9, 1e10, 1e11, 1e12, 1e13, 1e14, 1e15};

/* The four numbers between the separators at s[at[0]], … s[at[4]] (64
 * bytes can be read from the first one's start) into out[0 .. 4), and
 * true. False, and nothing written, if they are more than 64 bytes
 * together or one of them is not of the plain kind: blanks, a minus, then
 * digits with at most one dot among them, 16 characters in all, and a
 * whole number of digits that a double holds.
 *
 * What is known of each number (where it starts, how long it is, where
 * its dot is) is worked out for the four at once, in registers of four
 * 64-bit numbers whose bits are the 64 characters. */
BLK static inline bool four(const char *s, const uint32_t *at, float *out) {
    const uint32_t o = at[0] + 1;
    if (at[4] - o > 64) return false;
    const __m128i a0 = _mm_loadu_si128((const void *)at), a1 = _mm_loadu_si128((const void *)(at + 1));
    const __m128i r4 = _mm_sub_epi32(a0, _mm_set1_epi32((int)at[0])), L4 = _mm_sub_epi32(_mm_sub_epi32(a1, a0), _mm_set1_epi32(1));
    if (_mm_cmpgt_epu32_mask(_mm_sub_epi32(L4, _mm_set1_epi32(1)), _mm_set1_epi32(15))) return false; /* 1 … 16 characters each */
    const __m512i x = _mm512_loadu_si512((const void *)(s + o)), t = _mm512_sub_epi8(x, _mm512_set1_epi8('0'));
    const uint64_t dg = _mm512_cmple_epu8_mask(t, _mm512_set1_epi8(9)), dt = _mm512_cmpeq_epi8_mask(x, _mm512_set1_epi8('.'));
    const uint64_t mn = _mm512_cmpeq_epi8_mask(x, _mm512_set1_epi8('-')), sp = _mm512_cmpeq_epi8_mask(x, _mm512_set1_epi8(' '));
    const __m256i one = _mm256_set1_epi64x(1), r = _mm256_cvtepu32_epi64(r4), L = _mm256_cvtepu32_epi64(L4);
    const __m256i M = _mm256_sllv_epi64(_mm256_sub_epi64(_mm256_sllv_epi64(one, L), one), r); /* each number's characters */
    const __m256i DG = _mm256_set1_epi64x((long long)dg), DT = _mm256_set1_epi64x((long long)dt);
    const __m256i PRE = _mm256_set1_epi64x((long long)(sp | mn)), D = _mm256_and_si256(DT, M);
    /* every character one of the four kinds; blanks and the minus only in
     * front: at the start or behind a blank; one dot at most; a digit at least */
    const __m256i front = _mm256_or_si256(_mm256_sllv_epi64(one, r), _mm256_set1_epi64x((long long)(sp << 1)));
    __m256i bad = _mm256_andnot_si256(_mm256_or_si256(_mm256_or_si256(DG, DT), PRE), M);
    bad = _mm256_or_si256(bad, _mm256_andnot_si256(front, _mm256_and_si256(PRE, M)));
    bad = _mm256_or_si256(bad, _mm256_and_si256(D, _mm256_sub_epi64(D, one)));
    const __mmask8 dotted = _mm256_test_epi64_mask(D, D);
    if (!_mm256_testz_si256(bad, bad) || _mm256_test_epi64_mask(DG, M) != 15) return false;
    /* where the dot is in its number (255: nowhere), how many characters
     * stand in front of the digits */
    const __m256i dot = _mm256_mask_sub_epi64(_mm256_set1_epi64x(255), dotted,
                                              _mm256_popcnt_epi64(_mm256_andnot_si256(D, _mm256_sub_epi64(D, one))), r);
    const __m256i pre = _mm256_popcnt_epi64(_mm256_and_si256(PRE, M));
    /* per number, in four bytes: its length − 16, its dot, what is in
     * front, where it starts; each of them then in all 16 bytes of the
     * number's part of a register */
    __m256i par4 = _mm256_and_si256(_mm256_sub_epi64(L, _mm256_set1_epi64x(16)), _mm256_set1_epi64x(255));
    par4 = _mm256_or_si256(par4, _mm256_slli_epi64(dot, 8));
    par4 = _mm256_or_si256(par4, _mm256_or_si256(_mm256_slli_epi64(pre, 16), _mm256_slli_epi64(r, 24)));
    const __m512i par = _mm512_permutexvar_epi32(_mm512_setr_epi32(0, 0, 0, 0, 2, 2, 2, 2, 4, 4, 4, 4, 6, 6, 6, 6), _mm512_castsi256_si512(par4));
    const __m512i lenv = _mm512_shuffle_epi8(par, _mm512_setzero_si512()), dotv = _mm512_shuffle_epi8(par, _mm512_set1_epi8(1));
    const __m512i prev = _mm512_shuffle_epi8(par, _mm512_set1_epi8(2)), startv = _mm512_shuffle_epi8(par, _mm512_set1_epi8(3));
    /* the digits to the end of their 16 bytes, without the dot: place i of
     * them comes from character i + length − 16, those at or before the dot
     * from one further to the front; what stands in front of the digits
     * (and before the number) counts as zeros */
    __m512i from = _mm512_add_epi8(_mm512_broadcast_i32x4(_mm_loadu_si128((const void *)IOTA)), lenv);
    from = _mm512_mask_sub_epi8(from, _mm512_cmple_epi8_mask(from, dotv), from, _mm512_set1_epi8(1));
    __m512i v = _mm512_maskz_permutexvar_epi8(_mm512_cmpge_epi8_mask(from, prev), _mm512_add_epi8(from, startv), t);
    v = _mm512_maddubs_epi16(v, _mm512_set1_epi16(0x010a));  /* pairs: 10·a + b */
    v = _mm512_madd_epi16(v, _mm512_set1_epi32(0x00010064)); /* fours: 100·a + b */
    v = _mm512_packus_epi32(v, v);
    v = _mm512_madd_epi16(v, _mm512_set1_epi32(0x00012710)); /* eights: 10000·a + b */
    const __m512i w8 = _mm512_add_epi64(_mm512_mul_epu32(v, _mm512_set1_epi64(100000000)), _mm512_srli_epi64(v, 32));
    const __m256i w = _mm512_castsi512_si256(_mm512_permutexvar_epi64(_mm512_setr_epi64(0, 2, 4, 6, 0, 0, 0, 0), w8));
    if (!_mm256_testz_si256(_mm256_srli_epi64(w, 53), _mm256_set1_epi64x(-1))) return false; /* (a double does not hold it) */
    /* a whole number below 2^53 divided by a power of ten that is a double
     * itself (as many digits as stand behind the dot): rounded once, as the
     * text's nearest double */
    const __m256i k = _mm256_maskz_sub_epi64(dotted, _mm256_sub_epi64(L, one), dot);
    const __m512d ten = _mm512_permutex2var_pd(_mm512_loadu_pd(P10), _mm512_castsi256_si512(k), _mm512_loadu_pd(P10 + 8));
    const __m128 f = _mm256_cvtpd_ps(_mm256_div_pd(_mm256_cvtepu64_pd(w), _mm512_castpd512_pd256(ten)));
    const __mmask8 neg = _mm256_test_epi64_mask(_mm256_set1_epi64x((long long)mn), M);
    _mm_storeu_ps(out, _mm_xor_ps(f, _mm_castsi128_ps(_mm_maskz_set1_epi32(neg, (int)0x80000000u))));
    return true;
}

/* A piece of the text at a time: so many bytes' commas are looked for (and
 * room for their places). */
enum { PIECE = 2048 };

BLK bool vecblocks_numbers(const char *s, size_t n, float *out, size_t count) {
    uint32_t at[PIECE + 66];
    size_t done = 0, sep = 0; /* numbers read; the separator in front of the next one */
    while (done < count) {
        const size_t to = n - 1 - (sep + 1) > PIECE ? sep + 1 + PIECE : n - 1;
        const bool last = to == n - 1;
        at[0] = (uint32_t)sep;
        size_t m = commas(s, sep + 1, to, at + 1); /* numbers that end in this piece */
        if (last) at[++m] = (uint32_t)(n - 1);
        if (done + m > count) return false;
        size_t i = 0;
        for (; i + 4 <= m && (size_t)at[i] + 65 <= n; i += 4) { /* (64 bytes to read) */
            if (four(s, at + i, out + done + i)) continue;
            for (size_t j = i; j < i + 4; j++) { /* an exponent, many digits, other spaces … */
                if (!vector_number_between(s, n, at[j] + 1, at[j + 1], out + done + j)) return false;
            }
        }
        /* what is left of the piece: with the next one, unless there is none, or this one gave nothing */
        if (last || i == 0) {
            if (m == 0) return false; /* (no number is that long) */
            for (; i < m; i++) {
                if (!vector_number_between(s, n, at[i] + 1, at[i + 1], out + done + i)) return false;
            }
        }
        done += i;
        sep = at[i];
    }
    return true;
}
#else
bool vecblocks_there(void) { return false; }
size_t vecblocks_count(const char *s, size_t n) { return (void)s, (void)n, 0; }
bool vecblocks_numbers(const char *s, size_t n, float *out, size_t count) { return (void)s, (void)n, (void)out, (void)count, false; }
#endif

bool vecblocks_ready(void) {
    static int ready = -1;
    int v = __atomic_load_n(&ready, __ATOMIC_RELAXED);
    if (v < 0) {
        v = vecblocks_there() && strcmp(default_method("vector_parse"), "numbers") != 0;
        __atomic_store_n(&ready, v, __ATOMIC_RELAXED);
    }
    return v;
}
