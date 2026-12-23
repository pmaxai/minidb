/* Internals shared by vcache.c (coding, sync) and vcache_scan.c (query
 * bounds and the top-k candidate passes): the cache layout and the dot
 * product kernels. */
#ifndef MINIDB_VCACHE_INT_H
#define MINIDB_VCACHE_INT_H

#include "vcache.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "neon.h"
#include "rowslots.h"
#include "util.h"

#if defined(__x86_64__) || defined(__i386__)
#include <immintrin.h>
#define HAVE_X86 1
#endif

struct VCache {
    struct VCache *next;
    int col;
    bool l2;
    uint32_t dims;
    uint64_t version;
    /* the arrays below are by slot: a deleted row's slot is dead until many
     * are (rowslots.h), as closing its gap moves the codes of all later rows */
    RowSlots slots;
    size_t cap;        /* room in the arrays */
    int8_t *codes;     /* slots × dims */
    float *inv;        /* per row: the codes times inv give the vector */
    float *err;        /* per row: |x − codes·inv| (rounded up) */
    uint32_t pad4;     /* 4-bit copy (VNNI only, else 0): dims rounded up to 128 */
    uint8_t *codes4;   /* slots × pad4/2: codes −7…7 + 8 as nibbles (code4_row) */
    float *inv4, *err4;
    double *norm2;     /* l2: |x|² */
    int32_t *csum;     /* VNNI and dims ≤ 512: per row Σ codes (dot_vnni_cs) */
    size_t none;       /* rows without a distance (inv 0) */
    size_t nodd;       /* … or with one, but without codes (inv 0, err < 0) */
};

#ifdef HAVE_X86
/* AVX-512 VNNI: vpdpbusd multiplies unsigned by signed bytes, so the
 * int16 query is split as q = 256·(h − 128) + l with h, l in 0…255:
 * q·c = 256·Σh·c + Σl·c − 32768·Σc, three vpdpbusd per 64 dims instead
 * of widening the codes to 16 bits (sign-extend + vpmaddwd + add per 32).
 * Lane sums wrap modulo 2³², which is exact while each lane's true sum
 * fits in int32 (up to 4096 dims: 256 terms × 32767 × 127 per lane). */
#define VNNI_FN __attribute__((target("avx512f,avx512bw,avx512vnni")))
VNNI_FN static inline int64_t dot_vnni(const uint8_t *qh, const uint8_t *ql,
                                                                            const int8_t *c, uint32_t n) {
    __m512i h = _mm512_setzero_si512(), l = h, s = h;
    const __m512i ones = _mm512_set1_epi8(1);
    uint32_t i = 0;
    for (; i + 64 <= n; i += 64) {
        __m512i cv = _mm512_loadu_si512((const void *)(c + i));
        h = _mm512_dpbusd_epi32(h, _mm512_loadu_si512((const void *)(qh + i)), cv);
        l = _mm512_dpbusd_epi32(l, _mm512_loadu_si512((const void *)(ql + i)), cv);
        s = _mm512_dpbusd_epi32(s, ones, cv);
    }
    if (i < n) { /* (qh, ql padded with zeros to 64) */
        __m512i cv = _mm512_maskz_loadu_epi8((__mmask64)((1ULL << (n - i)) - 1), (const void *)(c + i));
        h = _mm512_dpbusd_epi32(h, _mm512_loadu_si512((const void *)(qh + i)), cv);
        l = _mm512_dpbusd_epi32(l, _mm512_loadu_si512((const void *)(ql + i)), cv);
        s = _mm512_dpbusd_epi32(s, ones, cv);
    }
    __m512i v = _mm512_sub_epi32(_mm512_add_epi32(_mm512_slli_epi32(h, 8), l), _mm512_slli_epi32(s, 15));
    __m512i lo = _mm512_cvtepi32_epi64(_mm512_castsi512_si256(v));
    __m512i hi = _mm512_cvtepi32_epi64(_mm512_extracti64x4_epi64(v, 1));
    return _mm512_reduce_add_epi64(_mm512_add_epi64(lo, hi));
}

/* dot_vnni for n ≤ 512 with the row's Σc stored (cs): two vpdpbusd per
 * 64 dims, and int32 sums: the true q·c fits in int32 (512 × 32767 × 127
 * < 2³¹), so lane and total sums that wrap modulo 2³² still give it. */
VNNI_FN static inline int64_t dot_vnni_cs(const uint8_t *qh, const uint8_t *ql, const int8_t *c, uint32_t n,
                                          int32_t cs) {
    __m512i h = _mm512_setzero_si512(), l = h;
    uint32_t i = 0;
    for (; i + 64 <= n; i += 64) {
        __m512i cv = _mm512_loadu_si512((const void *)(c + i));
        h = _mm512_dpbusd_epi32(h, _mm512_loadu_si512((const void *)(qh + i)), cv);
        l = _mm512_dpbusd_epi32(l, _mm512_loadu_si512((const void *)(ql + i)), cv);
    }
    if (i < n) { /* (qh, ql padded with zeros to 64) */
        __m512i cv = _mm512_maskz_loadu_epi8((__mmask64)((1ULL << (n - i)) - 1), (const void *)(c + i));
        h = _mm512_dpbusd_epi32(h, _mm512_loadu_si512((const void *)(qh + i)), cv);
        l = _mm512_dpbusd_epi32(l, _mm512_loadu_si512((const void *)(ql + i)), cv);
    }
    uint32_t r = (uint32_t)_mm512_reduce_add_epi32(_mm512_add_epi32(_mm512_slli_epi32(h, 8), l));
    return (int32_t)(r - ((uint32_t)cs << 15));
}

/* Σ q_j·u_j over one row's 4-bit codes u (0…15, as code4_row stores
 * them; nb chunks of 128 dims), the query as signed bytes q = 256·h + l
 * (h, l: pad4 bytes each). Lanes as dot_vnni: at most 256 terms of
 * 32639 × 15 each (4096 dims). */
VNNI_FN static inline __m512i dot4_lanes(const int8_t *qh, const int8_t *ql, const uint8_t *c, uint32_t nb) {
    __m512i h = _mm512_setzero_si512(), l = h;
    const __m512i m4 = _mm512_set1_epi8(0x0F);
    for (uint32_t b = 0; b < nb; b++) {
        __m512i v = _mm512_loadu_si512((const void *)(c + (size_t)b * 64));
        __m512i lo = _mm512_and_si512(v, m4), hi = _mm512_and_si512(_mm512_srli_epi16(v, 4), m4);
        h = _mm512_dpbusd_epi32(h, lo, _mm512_loadu_si512((const void *)(qh + (size_t)b * 128)));
        l = _mm512_dpbusd_epi32(l, lo, _mm512_loadu_si512((const void *)(ql + (size_t)b * 128)));
        h = _mm512_dpbusd_epi32(h, hi, _mm512_loadu_si512((const void *)(qh + (size_t)b * 128 + 64)));
        l = _mm512_dpbusd_epi32(l, hi, _mm512_loadu_si512((const void *)(ql + (size_t)b * 128 + 64)));
    }
    return _mm512_add_epi32(_mm512_slli_epi32(h, 8), l);
}

VNNI_FN static inline int64_t dot4_vnni(const int8_t *qh, const int8_t *ql, const uint8_t *c, uint32_t nb) {
    __m512i v = dot4_lanes(qh, ql, c, nb);
    __m512i lo = _mm512_cvtepi32_epi64(_mm512_castsi512_si256(v));
    __m512i hi = _mm512_cvtepi32_epi64(_mm512_extracti64x4_epi64(v, 1));
    return _mm512_reduce_add_epi64(_mm512_add_epi64(lo, hi));
}

/* Lane r of the result = the sum of v[r]'s 16 lanes (a transposed
 * reduction: 15 adds for 16 rows instead of a lane-crossing reduction
 * each). The sums wrap modulo 2³²: exact for the 4-bit dot products,
 * whose totals fit in int32 (4096 × 32639 × 15 < 2³¹). */
VNNI_FN static inline __m512i sum16_epi32(const __m512i *v) {
    __m512i a[8], b[4], c[2];
    for (int k = 0; k < 8; k++) {
        a[k] = _mm512_add_epi32(_mm512_unpacklo_epi32(v[2 * k], v[2 * k + 1]),
                                _mm512_unpackhi_epi32(v[2 * k], v[2 * k + 1]));
    }
    for (int k = 0; k < 4; k++) {
        b[k] = _mm512_add_epi32(_mm512_unpacklo_epi64(a[2 * k], a[2 * k + 1]),
                                _mm512_unpackhi_epi64(a[2 * k], a[2 * k + 1]));
    }
    for (int k = 0; k < 2; k++) {
        c[k] = _mm512_add_epi32(_mm512_shuffle_i32x4(b[2 * k], b[2 * k + 1], _MM_SHUFFLE(2, 0, 2, 0)),
                                _mm512_shuffle_i32x4(b[2 * k], b[2 * k + 1], _MM_SHUFFLE(3, 1, 3, 1)));
    }
    return _mm512_add_epi32(_mm512_shuffle_i32x4(c[0], c[1], _MM_SHUFFLE(2, 0, 2, 0)),
                            _mm512_shuffle_i32x4(c[0], c[1], _MM_SHUFFLE(3, 1, 3, 1)));
}
#endif

/* The int8 × int16 kernel chosen by vc_pick, and whether VNNI is used. */
extern int64_t (*vc_dot)(const int16_t *, const int8_t *, uint32_t);
extern bool vc_use_vnni;
void vc_pick(void);
int vc_ncpu(void);

/* The kernels sum int32 lanes; more than DOT_BLOCK dims could overflow
 * them (2·32767·127 per step), so long vectors go in blocks. */
enum { DOT_BLOCK = 4096 };

static inline int64_t dot_long(const int16_t *q, const int8_t *c, uint32_t n) {
    if (n <= DOT_BLOCK) return vc_dot(q, c, n);
    int64_t s = 0;
    for (uint32_t o = 0; o < n; o += DOT_BLOCK) s += vc_dot(q + o, c + o, n - o < DOT_BLOCK ? n - o : DOT_BLOCK);
    return s;
}

/* q·c for a prepared query (VNNI, or NEON's dot product, when qb is set). */
static inline int64_t dot_q(const int16_t *q, const uint8_t *qb, const int8_t *c, uint32_t n) {
#ifdef HAVE_X86
    if (qb) {
        size_t pad = (n + 63) / 64 * 64;
        int64_t s = 0;
        for (uint32_t o = 0; o < n; o += DOT_BLOCK) {
            s += dot_vnni(qb + o, qb + pad + o, c + o, n - o < DOT_BLOCK ? n - o : DOT_BLOCK);
        }
        return s;
    }
#elif defined(HAVE_NEON)
    if (qb) {
        const int8_t *h = (const int8_t *)qb, *l = h + (n + 63) / 64 * 64;
        int64_t s = 0;
        for (uint32_t o = 0; o < n; o += DOT_BLOCK) {
            s += neon_dot_split(h + o, l + o, c + o, n - o < DOT_BLOCK ? n - o : DOT_BLOCK);
        }
        return s;
    }
#else
    (void)qb;
#endif
    return dot_long(q, c, n);
}


#endif
