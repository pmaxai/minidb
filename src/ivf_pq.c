/* Method ivf_pq (exploration): product quantization of the rows' offsets
 * from their list's centroid, in pieces of PIECE dimensions with 16
 * centroids each (4 bits a piece: dims / 4 bytes a row with 2-dimension
 * pieces), the lists' codes laid out for scanning 32 rows at a time with
 * each piece's table of 16 byte-sized distances in a register (vpshufb),
 * as FAISS's fast-scan. A query's tables are made per list from its
 * offset to the centroid. */
#include "ivf_int.h"

#include <math.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

#include "threads.h"
#include "util.h"

#if defined(__x86_64__)
#include <immintrin.h>
#endif

enum { PIECE = 2, CENTS = 16, BLOCK = 32, TRAIN = 32768, ROUNDS = 12 };

struct IvfPq {
    uint32_t dims, m;      /* m pieces of PIECE dimensions (the last padded with zeros) */
    float *book;           /* m × CENTS × PIECE */
    float *bookt;          /* the same as m × PIECE × CENTS (the tables' loop runs over the centroids) */
    uint8_t **codes;       /* per list: ceil(n / BLOCK) blocks of m × 16 bytes */
    uint32_t *n;           /* per list: the members coded */
    int nlist;
    uint64_t version;      /* the index's when coded */
};

void ivf_pq_free(IvfPq *p) {
    if (!p) return;
    for (int c = 0; c < p->nlist; c++) free(p->codes[c]);
    free(p->codes);
    free(p->n);
    free(p->book);
    free(p->bookt);
    free(p);
}

/* x's piece j (zero padded). */
static void piece(const float *x, uint32_t dims, uint32_t j, float out[PIECE]) {
    for (int i = 0; i < PIECE; i++) {
        uint32_t d = j * PIECE + (uint32_t)i;
        out[i] = d < dims ? x[d] : 0;
    }
}

static int nearest(const float *book, const float v[PIECE]) {
    int best = 0;
    float bd = INFINITY;
    for (int c = 0; c < CENTS; c++) {
        float s = 0;
        for (int i = 0; i < PIECE; i++) s += (v[i] - book[c * PIECE + i]) * (v[i] - book[c * PIECE + i]);
        if (s < bd) bd = s, best = c;
    }
    return best;
}

/* k-means of the training offsets' piece j: 16 centroids. */
static void train_piece(const float *off, size_t nt, uint32_t dims, uint32_t j, float *book) {
    for (int c = 0; c < CENTS; c++) piece(off + (size_t)(c * nt / CENTS) * dims, dims, j, book + c * PIECE);
    double *sum = xmalloc(sizeof(double) * CENTS * PIECE);
    size_t cnt[CENTS];
    for (int r = 0; r < ROUNDS; r++) {
        memset(sum, 0, sizeof(double) * CENTS * PIECE);
        memset(cnt, 0, sizeof cnt);
        for (size_t t = 0; t < nt; t++) {
            float v[PIECE];
            piece(off + t * dims, dims, j, v);
            int c = nearest(book, v);
            cnt[c]++;
            for (int i = 0; i < PIECE; i++) sum[c * PIECE + i] += v[i];
        }
        for (int c = 0; c < CENTS; c++) {
            if (!cnt[c]) continue;
            for (int i = 0; i < PIECE; i++) book[c * PIECE + i] = (float)(sum[c * PIECE + i] / (double)cnt[c]);
        }
    }
    free(sum);
}

typedef struct CodeJob {
    const Ivf *ix;
    IvfPq *p;
    int col, from, to;
} CodeJob;

static void *code_run(void *arg) {
    CodeJob *j = arg;
    const Ivf *ix = j->ix;
    IvfPq *p = j->p;
    const uint32_t dims = ix->dims;
    float *x = xmalloc(sizeof(float) * (dims + PIECE));
    for (int c = j->from; c < j->to; c++) {
        const IvfList *L = &ix->lists[c];
        uint32_t nb = (L->n + BLOCK - 1) / BLOCK;
        uint8_t *out = xcalloc((size_t)nb * p->m * 16 + 1, 1);
        const float *cent = ix->cent + (size_t)c * dims;
        for (uint32_t r = 0; r < L->n; r++) {
            const IvfEntry *e = &ix->ent[L->ent[r]];
            if (!e->row || !ivf_row_vec(e->row, j->col, dims, ix->l2, x)) memcpy(x, cent, sizeof(float) * dims);
            for (uint32_t d = 0; d < dims; d++) x[d] -= cent[d];
            uint8_t *blk = out + (size_t)(r / BLOCK) * p->m * 16;
            uint32_t slot = r % BLOCK;
            for (uint32_t q = 0; q < p->m; q++) {
                float v[PIECE];
                piece(x, dims, q, v);
                uint8_t code = (uint8_t)nearest(p->book + (size_t)q * CENTS * PIECE, v);
                /* row slot < 16: low nibble of byte slot; else high nibble of byte slot − 16 */
                if (slot < 16) blk[q * 16 + slot] |= code;
                else blk[q * 16 + slot - 16] |= (uint8_t)(code << 4);
            }
        }
        p->codes[c] = out;
        p->n[c] = L->n;
    }
    free(x);
    return NULL;
}

IvfPq *ivf_pq_make(const Ivf *ix, int col) {
    const uint32_t dims = ix->dims;
    size_t total = 0;
    for (int c = 0; c < ix->nlist; c++) total += ix->lists[c].n;
    if (!total) return NULL;
    IvfPq *p = xcalloc(1, sizeof *p);
    p->dims = dims;
    p->m = (dims + PIECE - 1) / PIECE;
    p->nlist = ix->nlist;
    p->version = ix->version;
    p->book = xmalloc(sizeof(float) * p->m * CENTS * PIECE);
    p->codes = xcalloc((size_t)ix->nlist + 1, sizeof(uint8_t *));
    p->n = xcalloc((size_t)ix->nlist + 1, sizeof(uint32_t));
    /* training offsets: members spread over all lists */
    size_t nt = total < TRAIN ? total : TRAIN, got = 0;
    float *off = xmalloc(sizeof(float) * nt * dims + 1);
    float *x = xmalloc(sizeof(float) * (dims + 1));
    for (size_t t = 0; t < nt; t++) {
        size_t at = t * total / nt;
        int c = 0;
        while (at >= ix->lists[c].n) at -= ix->lists[c].n, c++;
        const IvfEntry *e = &ix->ent[ix->lists[c].ent[at]];
        if (!e->row || !ivf_row_vec(e->row, col, dims, ix->l2, x)) continue;
        const float *cent = ix->cent + (size_t)c * dims;
        for (uint32_t d = 0; d < dims; d++) off[got * dims + d] = x[d] - cent[d];
        got++;
    }
    free(x);
    for (uint32_t q = 0; q < p->m; q++) train_piece(off, got ? got : 1, dims, q, p->book + (size_t)q * CENTS * PIECE);
    free(off);
    p->bookt = xmalloc(sizeof(float) * p->m * CENTS * PIECE);
    for (uint32_t q = 0; q < p->m; q++) {
        for (int j = 0; j < CENTS; j++) {
            for (int i = 0; i < PIECE; i++) p->bookt[(q * PIECE + (uint32_t)i) * CENTS + (uint32_t)j] = p->book[(q * CENTS + (uint32_t)j) * PIECE + (uint32_t)i];
        }
    }
    int nth = threads_max();
    if (nth > 8) nth = 8;
    CodeJob jobs[8];
    for (int k = 0; k < nth; k++) jobs[k] = (CodeJob){ix, p, col, ix->nlist * k / nth, ix->nlist * (k + 1) / nth};
    threads_run(jobs, sizeof *jobs, nth, code_run);
    return p;
}

bool ivf_pq_fresh(const IvfPq *p, const Ivf *ix) {
    if (!p || p->nlist != ix->nlist || p->version != ix->version) return false;
    for (int c = 0; c < ix->nlist; c++) {
        if (p->n[c] != ix->lists[c].n) return false;
    }
    return true;
}

/* The query's table for list c: lut[q * 16 + j] in bytes, the distance²
 * of the query's offset piece q to centroid j as min_q + scale · byte;
 * returns Σ min_q in *bias. */
/* The distances² of each piece's 16 centroids from the query's piece:
 * d[q * 16 + j], the least per piece in lo[q]; returns the widest span. */
static float piece_d2(const IvfPq *p, const float *off, float *d, float *lo) {
    float span = 0;
    for (uint32_t q = 0; q < p->m; q++) {
        float v[PIECE];
        piece(off, p->dims, q, v);
        const float *bt = p->bookt + (size_t)q * PIECE * CENTS;
        float *dq = d + (size_t)q * CENTS;
        for (int j = 0; j < CENTS; j++) dq[j] = 0;
        for (int i = 0; i < PIECE; i++) {
            for (int j = 0; j < CENTS; j++) {
                float t = v[i] - bt[i * CENTS + j];
                dq[j] += t * t;
            }
        }
        float mn = dq[0], mx = dq[0];
        for (int j = 1; j < CENTS; j++) {
            mn = dq[j] < mn ? dq[j] : mn;
            mx = dq[j] > mx ? dq[j] : mx;
        }
        lo[q] = mn;
        span = mx - mn > span ? mx - mn : span;
    }
    return span;
}

#if defined(__x86_64__)
__attribute__((target("avx512f"))) static float piece_d2_avx512(const IvfPq *p, const float *off, float *d, float *lo) {
    __m512 span = _mm512_setzero_ps();
    for (uint32_t q = 0; q < p->m; q++) {
        const float *bt = p->bookt + (size_t)q * PIECE * CENTS;
        __m512 acc = _mm512_setzero_ps();
        for (int i = 0; i < PIECE; i++) {
            uint32_t at = q * PIECE + (uint32_t)i;
            __m512 t = _mm512_sub_ps(_mm512_set1_ps(at < p->dims ? off[at] : 0), _mm512_loadu_ps(bt + i * CENTS));
            acc = _mm512_fmadd_ps(t, t, acc);
        }
        _mm512_storeu_ps(d + (size_t)q * CENTS, acc);
        float mn = _mm512_reduce_min_ps(acc);
        lo[q] = mn;
        span = _mm512_max_ps(span, _mm512_sub_ps(acc, _mm512_set1_ps(mn)));
    }
    return _mm512_reduce_max_ps(span);
}

__attribute__((target("avx512f,avx512bw"))) static void bytes_avx512(const float *d, const float *lo, uint32_t m,
                                                                     float inv, uint8_t *lut) {
    for (uint32_t q = 0; q < m; q++) {
        __m512 u = _mm512_mul_ps(_mm512_sub_ps(_mm512_loadu_ps(d + (size_t)q * CENTS), _mm512_set1_ps(lo[q])),
                                 _mm512_set1_ps(inv));
        __m512i b = _mm512_cvtps_epi32(_mm512_min_ps(u, _mm512_set1_ps(255))); /* (rounds to nearest) */
        _mm_storeu_si128((__m128i *)(void *)(lut + (size_t)q * 16), _mm512_cvtusepi32_epi8(b));
    }
}
#endif

void ivf_pq_table(const IvfPq *p, const float *off, uint8_t *lut, float *bias, float *scale) {
    float *d = xmalloc(sizeof(float) * p->m * CENTS);
    float *lo = xmalloc(sizeof(float) * p->m);
#if defined(__x86_64__)
    const bool wide = __builtin_cpu_supports("avx512bw");
    const float span = wide ? piece_d2_avx512(p, off, d, lo) : piece_d2(p, off, d, lo);
#else
    const float span = piece_d2(p, off, d, lo);
#endif
    float sum = 0;
    for (uint32_t q = 0; q < p->m; q++) sum += lo[q];
    const float s = span > 0 ? span / 255 : 1, inv = 1 / s;
#if defined(__x86_64__)
    if (wide) {
        bytes_avx512(d, lo, p->m, inv, lut);
    } else
#endif
    {
        for (uint32_t q = 0; q < p->m; q++) {
            for (int j = 0; j < CENTS; j++) {
                float u = (d[q * CENTS + j] - lo[q]) * inv + 0.5f;
                lut[q * 16 + j] = (uint8_t)(int)(u < 255 ? u : 255);
            }
        }
    }
    *bias = sum;
    *scale = s;
    free(d);
    free(lo);
}

/* The sums of a block's 32 rows from the 16-bit accumulators: a (bytes in
 * pairs: even + 256 · odd, wrapping) and b (the odd bytes alone), for rows
 * 0-15 (low nibbles) and 16-31 (high), as FAISS does to add bytes without
 * widening them. */
#if defined(__x86_64__)
__attribute__((target("avx2"))) static void block_sums(__m128i a0, __m128i b0, __m128i a1, __m128i b1, uint16_t *out) {
    __m128i e0 = _mm_sub_epi16(a0, _mm_slli_epi16(b0, 8)), e1 = _mm_sub_epi16(a1, _mm_slli_epi16(b1, 8));
    _mm_storeu_si128((__m128i *)(void *)out, _mm_unpacklo_epi16(e0, b0));
    _mm_storeu_si128((__m128i *)(void *)(out + 8), _mm_unpackhi_epi16(e0, b0));
    _mm_storeu_si128((__m128i *)(void *)(out + 16), _mm_unpacklo_epi16(e1, b1));
    _mm_storeu_si128((__m128i *)(void *)(out + 24), _mm_unpackhi_epi16(e1, b1));
}

__attribute__((target("avx2"))) static __m128i halves(__m256i x) {
    return _mm_add_epi16(_mm256_castsi256_si128(x), _mm256_extracti128_si256(x, 1));
}

__attribute__((target("avx512f,avx512bw"))) static void scan_avx512(const uint8_t *codes, uint32_t m, uint32_t nb,
                                                                    const uint8_t *lut, uint16_t *out) {
    const __m512i low4 = _mm512_set1_epi8(0x0F);
    const uint32_t whole = m / 4 * 4;
    const __mmask64 rest = (m - whole) ? (~0ULL >> (64 - 16 * (m - whole))) : 0;
    for (uint32_t b = 0; b < nb; b++, codes += (size_t)m * 16) {
        __m512i a0 = _mm512_setzero_si512(), b0 = a0, a1 = a0, b1 = a0;
        for (uint32_t q = 0; q <= whole; q += 4) { /* four pieces a register, one per 128-bit lane */
            __m512i c, t;
            if (q < whole) {
                c = _mm512_loadu_si512((const void *)(codes + q * 16));
                t = _mm512_loadu_si512((const void *)(lut + q * 16));
            } else if (rest) {
                c = _mm512_maskz_loadu_epi8(rest, codes + q * 16);
                t = _mm512_maskz_loadu_epi8(rest, lut + q * 16); /* zero tables: nothing added */
            } else {
                break;
            }
            __m512i lo = _mm512_shuffle_epi8(t, _mm512_and_si512(c, low4));
            __m512i hi = _mm512_shuffle_epi8(t, _mm512_and_si512(_mm512_srli_epi16(c, 4), low4));
            a0 = _mm512_add_epi16(a0, lo);
            b0 = _mm512_add_epi16(b0, _mm512_srli_epi16(lo, 8));
            a1 = _mm512_add_epi16(a1, hi);
            b1 = _mm512_add_epi16(b1, _mm512_srli_epi16(hi, 8));
        }
#define LANES(x) halves(_mm256_add_epi16(_mm512_castsi512_si256(x), _mm512_extracti64x4_epi64(x, 1)))
        block_sums(LANES(a0), LANES(b0), LANES(a1), LANES(b1), out + (size_t)b * BLOCK);
#undef LANES
    }
}

__attribute__((target("avx2"))) static void scan_avx2(const uint8_t *codes, uint32_t m, uint32_t nb, const uint8_t *lut,
                                                      uint16_t *out) {
    const __m256i low4 = _mm256_set1_epi8(0x0F);
    for (uint32_t b = 0; b < nb; b++, codes += (size_t)m * 16) {
        __m256i a0 = _mm256_setzero_si256(), b0 = a0, a1 = a0, b1 = a0;
        uint32_t q = 0;
        for (; q + 2 <= m; q += 2) { /* two pieces a register, one per 128-bit lane */
            __m256i c = _mm256_loadu_si256((const __m256i *)(const void *)(codes + q * 16));
            __m256i t = _mm256_loadu_si256((const __m256i *)(const void *)(lut + q * 16));
            __m256i lo = _mm256_shuffle_epi8(t, _mm256_and_si256(c, low4));
            __m256i hi = _mm256_shuffle_epi8(t, _mm256_and_si256(_mm256_srli_epi16(c, 4), low4));
            a0 = _mm256_add_epi16(a0, lo);
            b0 = _mm256_add_epi16(b0, _mm256_srli_epi16(lo, 8));
            a1 = _mm256_add_epi16(a1, hi);
            b1 = _mm256_add_epi16(b1, _mm256_srli_epi16(hi, 8));
        }
        __m128i x0 = halves(a0), y0 = halves(b0), x1 = halves(a1), y1 = halves(b1);
        if (q < m) {
            __m128i c = _mm_loadu_si128((const __m128i *)(const void *)(codes + q * 16));
            __m128i t = _mm_loadu_si128((const __m128i *)(const void *)(lut + q * 16));
            __m128i lo = _mm_shuffle_epi8(t, _mm_and_si128(c, _mm_set1_epi8(0x0F)));
            __m128i hi = _mm_shuffle_epi8(t, _mm_and_si128(_mm_srli_epi16(c, 4), _mm_set1_epi8(0x0F)));
            x0 = _mm_add_epi16(x0, lo), y0 = _mm_add_epi16(y0, _mm_srli_epi16(lo, 8));
            x1 = _mm_add_epi16(x1, hi), y1 = _mm_add_epi16(y1, _mm_srli_epi16(hi, 8));
        }
        block_sums(x0, y0, x1, y1, out + (size_t)b * BLOCK);
    }
}
#endif

void ivf_pq_scan(const IvfPq *p, int list, const uint8_t *lut, uint16_t *out) {
    const uint32_t n = p->n[list], nb = (n + BLOCK - 1) / BLOCK;
    const uint8_t *codes = p->codes[list];
#if defined(__x86_64__)
    if (__builtin_cpu_supports("avx512bw")) {
        scan_avx512(codes, p->m, nb, lut, out);
        return;
    }
    if (__builtin_cpu_supports("avx2")) {
        scan_avx2(codes, p->m, nb, lut, out);
        return;
    }
#endif
    for (uint32_t b = 0; b < nb; b++, codes += (size_t)p->m * 16) {
        for (int r = 0; r < BLOCK; r++) {
            uint32_t s = 0;
            for (uint32_t q = 0; q < p->m; q++) {
                uint8_t c = codes[q * 16 + (r & 15)];
                s += lut[q * 16 + (r < 16 ? c & 15 : c >> 4)];
            }
            out[(size_t)b * BLOCK + (size_t)r] = (uint16_t)s;
        }
    }
}

bool ivf_pq_ready(Ivf *ix, int col) {
    if (!ix->est) return false;
    if (!ivf_pq_fresh(ix->pq, ix)) {
        ivf_pq_free(ix->pq);
        ix->pq = ivf_pq_make(ix, col);
        if (getenv("MINIDB_VTIME")) fprintf(stderr, "pq made\n");
    }
    return ix->pq != NULL;
}

void ivf_pq_prefetch(const IvfPq *p, int list) {
    const char *c = (const char *)p->codes[list];
    const size_t bytes = (size_t)(p->n[list] + BLOCK - 1) / BLOCK * p->m * 16;
    for (size_t o = 0; o < bytes; o += 64) __builtin_prefetch(c + o, 0, 2);
}

uint32_t ivf_pq_pieces(const IvfPq *p) { return p->m; }
