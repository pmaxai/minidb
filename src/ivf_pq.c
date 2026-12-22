/* Method ivf_pq (exploration): product quantization of the rows' offsets
 * from their list's centroid, in pieces of 4 dimensions with 16
 * centroids each (4 bits a piece: dims / 4 bytes a row with 2-dimension pieces), the lists' codes
 * laid out for scanning 32 rows at a time with each piece's table of 16
 * byte-sized distances in a register (vpshufb), as FAISS's fast-scan. A
 * query's tables are made per list from its offset to the centroid. */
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
void ivf_pq_table(const IvfPq *p, const float *off, uint8_t *lut, float *bias, float *scale) {
    float *d = xmalloc(sizeof(float) * p->m * CENTS);
    float *lo = xmalloc(sizeof(float) * p->m);
    float span = 0, sum = 0;
    for (uint32_t q = 0; q < p->m; q++) {
        float v[PIECE];
        piece(off, p->dims, q, v);
        const float *bk = p->book + (size_t)q * CENTS * PIECE;
        float mn = INFINITY, mx = 0;
        for (int j = 0; j < CENTS; j++) {
            float s = 0;
            for (int i = 0; i < PIECE; i++) s += (v[i] - bk[j * PIECE + i]) * (v[i] - bk[j * PIECE + i]);
            d[q * CENTS + j] = s;
            mn = s < mn ? s : mn;
            mx = s > mx ? s : mx;
        }
        lo[q] = mn;
        sum += mn;
        span = mx - mn > span ? mx - mn : span;
    }
    float s = span > 0 ? span / 255 : 1, inv = 1 / s;
    for (uint32_t q = 0; q < p->m; q++) {
        for (int j = 0; j < CENTS; j++) {
            float u = (d[q * CENTS + j] - lo[q]) * inv + 0.5f;
            lut[q * 16 + j] = (uint8_t)(u > 255 ? 255 : u);
        }
    }
    *bias = sum;
    *scale = s;
    free(d);
    free(lo);
}

#if defined(__x86_64__)
__attribute__((target("avx2"))) static void scan_avx2(const uint8_t *codes, uint32_t m, uint32_t nb, const uint8_t *lut,
                                                      uint16_t *out) {
    const __m256i low4 = _mm256_set1_epi8(0x0F);
    for (uint32_t b = 0; b < nb; b++, codes += (size_t)m * 16) {
        __m256i acc0 = _mm256_setzero_si256(), acc1 = acc0; /* rows 0-15 / 16-31, 16-bit sums */
        uint32_t q = 0;
        for (; q + 2 <= m; q += 2) { /* two pieces per 256-bit register (one per 128-bit half) */
            __m256i c = _mm256_loadu_si256((const __m256i *)(const void *)(codes + q * 16));
            __m256i t = _mm256_loadu_si256((const __m256i *)(const void *)(lut + q * 16));
            __m256i lo = _mm256_shuffle_epi8(t, _mm256_and_si256(c, low4));
            __m256i hi = _mm256_shuffle_epi8(t, _mm256_and_si256(_mm256_srli_epi16(c, 4), low4));
            /* each half holds 16 rows of one piece: add both halves into the sums */
            acc0 = _mm256_add_epi16(acc0, _mm256_cvtepu8_epi16(_mm256_castsi256_si128(lo)));
            acc0 = _mm256_add_epi16(acc0, _mm256_cvtepu8_epi16(_mm256_extracti128_si256(lo, 1)));
            acc1 = _mm256_add_epi16(acc1, _mm256_cvtepu8_epi16(_mm256_castsi256_si128(hi)));
            acc1 = _mm256_add_epi16(acc1, _mm256_cvtepu8_epi16(_mm256_extracti128_si256(hi, 1)));
        }
        for (; q < m; q++) {
            __m128i c = _mm_loadu_si128((const __m128i *)(const void *)(codes + q * 16));
            __m128i t = _mm_loadu_si128((const __m128i *)(const void *)(lut + q * 16));
            __m128i lo = _mm_shuffle_epi8(t, _mm_and_si128(c, _mm_set1_epi8(0x0F)));
            __m128i hi = _mm_shuffle_epi8(t, _mm_and_si128(_mm_srli_epi16(c, 4), _mm_set1_epi8(0x0F)));
            acc0 = _mm256_add_epi16(acc0, _mm256_cvtepu8_epi16(lo));
            acc1 = _mm256_add_epi16(acc1, _mm256_cvtepu8_epi16(hi));
        }
        _mm256_storeu_si256((__m256i *)(void *)(out + (size_t)b * BLOCK), acc0);
        _mm256_storeu_si256((__m256i *)(void *)(out + (size_t)b * BLOCK + 16), acc1);
    }
}
#endif

void ivf_pq_scan(const IvfPq *p, int list, const uint8_t *lut, uint16_t *out) {
    const uint32_t n = p->n[list], nb = (n + BLOCK - 1) / BLOCK;
    const uint8_t *codes = p->codes[list];
#if defined(__x86_64__)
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

uint32_t ivf_pq_pieces(const IvfPq *p) { return p->m; }
