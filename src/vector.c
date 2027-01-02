#include "vector.h"
#include "neon.h"
#include "util.h"
#include "vecfmt.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef __x86_64__
#include <immintrin.h>
#elif defined(NEON_MODEL)
#include "../unittests/neon_model.h"
#elif defined(HAVE_NEON)
#include <arm_neon.h>
#endif

static size_t skip_ws(const char *s, size_t n, size_t i) {
    while (i < n && (s[i] == ' ' || s[i] == '\t' || s[i] == '\n' || s[i] == '\r')) i++;
    return i;
}

static bool is_num_char(char c) {
    return (unsigned char)(c - '0') < 10 || c == '.' || c == '-' || c == '+' || c == 'e' || c == 'E';
}

#if defined(__x86_64__) || defined(HAVE_NEON)
static const double p10[16] = {1, 1e1, 1e2, 1e3, 1e4, 1e5, 1e6, 1e7, 1e8, 1e9, 1e10, 1e11, 1e12, 1e13, 1e14, 1e15};
#endif

/* plain_number: a number of up to 16 characters without an exponent at p
 * (with 16 readable bytes), its digits read all at once: returns its length,
 * 0 if it is not one of these. The value is the double nearest to the
 * decimal number, as parse_double gives it: a whole number below 2^53
 * divided by a power of ten that is a double itself is rounded only once. */
#ifdef __x86_64__
__attribute__((target("sse4.1"))) static inline size_t plain_number(const char *p, double *out) {
    __m128i x = _mm_loadu_si128((const __m128i *)(const void *)p), t = _mm_sub_epi8(x, _mm_set1_epi8('0'));
    unsigned digits = (unsigned)_mm_movemask_epi8(_mm_cmpeq_epi8(_mm_min_epu8(t, _mm_set1_epi8(9)), t));
    unsigned dots = (unsigned)_mm_movemask_epi8(_mm_cmpeq_epi8(x, _mm_set1_epi8('.')));
    unsigned end = ~(digits | (dots & -dots)) & 0xffff; /* (the first dot belongs to it) */
    if (!end) return 0;
    int len = __builtin_ctz(end), dot = dots ? __builtin_ctz(dots) : 16;
    if (dot >= len) dot = -1;
    if (len - (dot >= 0) <= 0 || p[len] == '.' || (p[len] | 32) == 'e' || p[len] == '-' || p[len] == '+') return 0;
    /* digits moved to the end, over the dot */
    __m128i from = _mm_add_epi8(_mm_setr_epi8(0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15), _mm_set1_epi8((char)(len - 16)));
    from = _mm_add_epi8(from, _mm_or_si128(_mm_cmplt_epi8(from, _mm_set1_epi8((char)dot)), _mm_cmpeq_epi8(from, _mm_set1_epi8((char)dot))));
    t = _mm_shuffle_epi8(t, from);
    t = _mm_maddubs_epi16(t, _mm_set1_epi16(0x010a));     /* pairs: 10·a + b */
    t = _mm_madd_epi16(t, _mm_set1_epi32(0x00010064));    /* fours: 100·a + b */
    t = _mm_packus_epi32(t, t);
    t = _mm_madd_epi16(t, _mm_set1_epi32(0x00012710));    /* eights: 10000·a + b */
    uint64_t w = (uint64_t)(uint32_t)_mm_cvtsi128_si32(t) * 100000000 + (uint32_t)_mm_extract_epi32(t, 1);
    if (w >> 53) return 0;
    *out = (double)w / p10[dot < 0 ? 0 : len - 1 - dot];
    return (size_t)len;
}
#elif defined(HAVE_NEON)
/* Four bits per byte of a mask. */
static inline uint64_t nibbles(uint8x16_t m) { return vget_lane_u64(vreinterpret_u64_u8(vshrn_n_u16(vreinterpretq_u16_u8(m), 4)), 0); }

static inline size_t plain_number(const char *p, double *out) {
    static const int8_t iota[16] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
    static const uint8_t tens[16] = {10, 1, 10, 1, 10, 1, 10, 1, 10, 1, 10, 1, 10, 1, 10, 1};
    static const uint16_t hundreds[8] = {100, 1, 100, 1, 100, 1, 100, 1};
    static const uint32_t myriads[4] = {10000, 1, 10000, 1};
    const uint8x16_t x = vld1q_u8((const uint8_t *)p), t = vsubq_u8(x, vdupq_n_u8('0'));
    const uint64_t dots = nibbles(vceqq_u8(x, vdupq_n_u8('.')));
    const uint64_t end = ~(nibbles(vcleq_u8(t, vdupq_n_u8(9))) | (dots & -dots) * 15); /* (the first dot belongs to it) */
    if (!end) return 0;
    const int len = __builtin_ctzll(end) / 4;
    int dot = dots ? __builtin_ctzll(dots) / 4 : 16;
    if (dot >= len) dot = -1;
    if (len - (dot >= 0) <= 0 || p[len] == '.' || (p[len] | 32) == 'e' || p[len] == '-' || p[len] == '+') return 0;
    /* digits moved to the end, over the dot (places below 0: zeros) */
    int8x16_t from = vaddq_s8(vld1q_s8(iota), vdupq_n_s8((int8_t)(len - 16)));
    from = vaddq_s8(from, vreinterpretq_s8_u8(vcleq_s8(from, vdupq_n_s8((int8_t)dot))));
    const uint16x8_t pairs = vpaddlq_u8(vmulq_u8(vqtbl1q_u8(t, vreinterpretq_u8_s8(from)), vld1q_u8(tens)));
    const uint32x4_t fours = vpaddlq_u16(vmulq_u16(pairs, vld1q_u16(hundreds)));
    const uint64x2_t eights = vpaddlq_u32(vmulq_u32(fours, vld1q_u32(myriads)));
    const uint64_t w = vgetq_lane_u64(eights, 0) * 100000000 + vgetq_lane_u64(eights, 1);
    if (w >> 53) return 0;
    *out = (double)w / p10[dot < 0 ? 0 : len - 1 - dot];
    return (size_t)len;
}
#endif

size_t decimal_quick(const char *s, size_t n, double *out) {
#if defined(__x86_64__) || defined(HAVE_NEON)
#ifdef __x86_64__
    const bool can = __builtin_cpu_supports("sse4.1");
#else
    const bool can = true;
#endif
    if (n >= 18 && can) {
        const bool neg = *s == '-';
        size_t len = plain_number(s + neg, out);
        if (len && neg) *out = -*out;
        return len ? len + neg : 0;
    }
#endif
    (void)s, (void)n, (void)out;
    return 0;
}

/* The number at s[i], which has to end where the number characters end;
 * its length, 0 if it is none. */
static size_t number_at(const char *s, size_t n, size_t i, double *d) {
    size_t len = decimal_quick(s + i, n - i, d);
    if (len) return len;
    size_t j = i;
    while (j < n && j - i < 63 && is_num_char(s[j])) j++;
    return j == i || parse_double(s + i, j - i, d) != j - i || !isfinite(*d) ? 0 : j - i;
}

bool vector_from_json(Arena *a, const char *s, size_t n, Value *out, DbError *err, uint32_t off) {
    size_t i = skip_ws(s, n, 0);
    if (i >= n || s[i] != '[') goto bad;
    i++;
    VEC(float) vals = {0};
    float few[1024]; /* (most vectors: no memory to get and grow) */
    size_t nfew = 0;
    i = skip_ws(s, n, i);
    if (i < n && s[i] == ']') {
        i++;
    } else {
        for (;;) {
            double d = 0;
            size_t len = number_at(s, n, i, &d);
            if (!len) {
                i = skip_ws(s, n, i);
                len = number_at(s, n, i, &d);
            }
            if (!len) {
                vec_free(&vals);
                goto bad;
            }
            if (nfew < sizeof few / sizeof *few) few[nfew++] = (float)d;
            else vec_push(&vals, (float)d);
            i += len;
            if (i < n && s[i] != ',' && s[i] != ']') i = skip_ws(s, n, i);
            if (i < n && s[i] == ',') {
                i++;
                continue;
            }
            if (i < n && s[i] == ']') {
                i++;
                break;
            }
            vec_free(&vals);
            goto bad;
        }
    }
    if (skip_ws(s, n, i) != n) {
        vec_free(&vals);
        goto bad;
    }
    float *f = arena_alloc_raw(a, sizeof(float) * (nfew + vals.len + 1));
    memcpy(f, few, sizeof(float) * nfew);
    if (vals.len) memcpy(f + nfew, vals.items, sizeof(float) * vals.len);
    out->type = VT_VECTOR;
    out->n = (uint32_t)(nfew + vals.len);
    out->u.v = f;
    vec_free(&vals);
    return true;
bad:
    db_error(err, "syntax_error", off, "malformed vector: expected a JSON array of numbers");
    db_error_hint(err, "expected a JSON array of numbers like '[0.1, 0.2, 0.3]', found '%.*s%s'", n > 40 ? 40 : (int)n, s,
                  n > 40 ? "…" : "");
    return false;
}

void vector_to_json(StrBuf *sb, const float *v, uint32_t n) {
    sb_putc(sb, '[');
    vecfmt_text(sb, v, n);
    sb_putc(sb, ']');
}
