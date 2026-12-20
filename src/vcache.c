/* Compact int8 copies of vector columns with exact error bounds: see
 * vcache.h. */
#include "vcache.h"

#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "util.h"
#include "vcache_kern.h"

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
    size_t n, cap;
    int8_t *codes;     /* n × dims */
    float *inv;        /* per row: the codes times inv give the vector */
    float *err;        /* per row: |x − codes·inv| (rounded up) */
    uint32_t pad4;     /* 4-bit copy (VNNI only, else 0): dims rounded up to 128 */
    uint8_t *codes4;   /* n × pad4/2: codes −7…7 + 8 as nibbles (code4_row) */
    float *inv4, *err4;
    double *norm2;     /* l2: |x|² */
    int32_t *csum;     /* VNNI and dims ≤ 512: per row Σ codes (dot_vnni_cs) */
    Row **rows;        /* the row each position held when coded; a reference
                          is held, so its address cannot come back as a
                          different row (rows are immutable) */
    size_t nbad;
};

/* ---- int8 × int16 dot products ---- */

static int64_t dot_scalar(const int16_t *q, const int8_t *c, uint32_t n) {
    int64_t s = 0;
    for (uint32_t i = 0; i < n; i++) s += (int32_t)q[i] * c[i];
    return s;
}

#ifdef HAVE_X86
__attribute__((target("avx2"))) static int64_t dot_avx2(const int16_t *q, const int8_t *c, uint32_t n) {
    __m256i acc0 = _mm256_setzero_si256(), acc1 = acc0;
    uint32_t i = 0;
    for (; i + 32 <= n; i += 32) {
        __m256i c0 = _mm256_cvtepi8_epi16(_mm_loadu_si128((const __m128i *)(c + i)));
        __m256i c1 = _mm256_cvtepi8_epi16(_mm_loadu_si128((const __m128i *)(c + i + 16)));
        acc0 = _mm256_add_epi32(acc0, _mm256_madd_epi16(c0, _mm256_loadu_si256((const __m256i *)(q + i))));
        acc1 = _mm256_add_epi32(acc1, _mm256_madd_epi16(c1, _mm256_loadu_si256((const __m256i *)(q + i + 16))));
    }
    for (; i + 16 <= n; i += 16) {
        __m256i c0 = _mm256_cvtepi8_epi16(_mm_loadu_si128((const __m128i *)(c + i)));
        acc0 = _mm256_add_epi32(acc0, _mm256_madd_epi16(c0, _mm256_loadu_si256((const __m256i *)(q + i))));
    }
    /* each lane holds at most 2 × 24 products of |q| ≤ 32767, |c| ≤ 127
     * per 384 dims: well inside int32; summed in 64 bits */
    __m256i acc = _mm256_add_epi32(acc0, acc1);
    int32_t lanes[8];
    _mm256_storeu_si256((__m256i *)lanes, acc);
    int64_t s = 0;
    for (int j = 0; j < 8; j++) s += lanes[j];
    for (; i < n; i++) s += (int32_t)q[i] * c[i];
    return s;
}
#endif

#ifdef HAVE_X86
__attribute__((target("avx512f,avx512bw"))) static int64_t dot_avx512(const int16_t *q, const int8_t *c, uint32_t n) {
    __m512i acc0 = _mm512_setzero_si512(), acc1 = acc0;
    uint32_t i = 0;
    for (; i + 64 <= n; i += 64) {
        __m512i c0 = _mm512_cvtepi8_epi16(_mm256_loadu_si256((const __m256i *)(c + i)));
        __m512i c1 = _mm512_cvtepi8_epi16(_mm256_loadu_si256((const __m256i *)(c + i + 32)));
        acc0 = _mm512_add_epi32(acc0, _mm512_madd_epi16(c0, _mm512_loadu_si512((const void *)(q + i))));
        acc1 = _mm512_add_epi32(acc1, _mm512_madd_epi16(c1, _mm512_loadu_si512((const void *)(q + i + 32))));
    }
    for (; i + 32 <= n; i += 32) {
        __m512i c0 = _mm512_cvtepi8_epi16(_mm256_loadu_si256((const __m256i *)(c + i)));
        acc0 = _mm512_add_epi32(acc0, _mm512_madd_epi16(c0, _mm512_loadu_si512((const void *)(q + i))));
    }
    int64_t s = _mm512_reduce_add_epi32(_mm512_add_epi32(acc0, acc1));
    for (; i < n; i++) s += (int32_t)q[i] * c[i];
    return s;
}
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

static int64_t (*dot)(const int16_t *, const int8_t *, uint32_t) = NULL;
static bool use_vnni;

/* The kernels sum int32 lanes; more than DOT_BLOCK dims could overflow
 * them (2·32767·127 per step), so long vectors go in blocks. */
enum { DOT_BLOCK = 4096 };

static int64_t dot_long(const int16_t *q, const int8_t *c, uint32_t n) {
    if (n <= DOT_BLOCK) return dot(q, c, n);
    int64_t s = 0;
    for (uint32_t o = 0; o < n; o += DOT_BLOCK) s += dot(q + o, c + o, n - o < DOT_BLOCK ? n - o : DOT_BLOCK);
    return s;
}

/* q·c for a prepared query (VNNI when qb is set). */
static int64_t dot_q(const int16_t *q, const uint8_t *qb, const int8_t *c, uint32_t n) {
#ifdef HAVE_X86
    if (qb) {
        size_t pad = (n + 63) / 64 * 64;
        int64_t s = 0;
        for (uint32_t o = 0; o < n; o += DOT_BLOCK) {
            s += dot_vnni(qb + o, qb + pad + o, c + o, n - o < DOT_BLOCK ? n - o : DOT_BLOCK);
        }
        return s;
    }
#else
    (void)qb;
#endif
    return dot_long(q, c, n);
}

/* ---- coding rows ---- */

static void (*stat_k)(const float *, uint32_t, double *, float *) = NULL;
static double (*code_k)(const float *, uint32_t, float, double, double, int8_t *, int) = NULL;

/* Codes row r's vector at position i; false if it has none usable. */
static void pick(void) {
    if (dot) return;
    dot = dot_scalar;
    stat_k = vc_stat_scalar;
    code_k = vc_code_scalar;
#ifdef HAVE_X86
    if (__builtin_cpu_supports("avx2") && __builtin_cpu_supports("fma")) {
        dot = dot_avx2;
        stat_k = vc_stat_avx2;
        code_k = vc_code_avx2;
    }
    if (__builtin_cpu_supports("avx512bw") && !getenv("MINIDB_SQ8_AVX2")) {
        dot = dot_avx512;
        use_vnni = __builtin_cpu_supports("avx512vnni") && !getenv("MINIDB_SQ8_NO_VNNI");
    }
#endif
}

/* The 4-bit copy of row i (x·rn): codes −7…7 for the best of three
 * scales (clipping the largest values can lower the error; the error is
 * measured on the codes kept, so the bounds stay rigorous), stored as
 * nibbles code + 8: in each chunk of 128 dims, byte j holds dim j (low
 * nibble) and dim j + 64 (high); dims past the end hold 8 (their query
 * part is 0). */
static void code4_row(VCache *vc, size_t i, const float *x, double rn, double mxn) {
    uint32_t d = vc->dims; /* ≤ 4096 (vcache_get) */
    int8_t tmp[4096], best[4096];
    double be = INFINITY;
    float binv = 1.0f;
    static const double clip[3] = {1.0, 0.8, 0.62};
    for (int t = 0; t < 3; t++) {
        float s = mxn > 0 ? (float)(7.0 / (mxn * clip[t])) : 1.0f, inv = 1.0f / s;
        double e2 = code_k(x, d, (float)(rn * s), rn, inv, tmp, 7);
        if (e2 < be) {
            be = e2;
            binv = inv;
            memcpy(best, tmp, d);
        }
    }
    uint8_t *o = vc->codes4 + i * (vc->pad4 / 2);
    for (uint32_t b = 0; b < vc->pad4; b += 128) {
        for (uint32_t j = 0; j < 64; j++) {
            uint32_t a = b + j, c = b + 64 + j;
            int lo = a < d ? best[a] + 8 : 8, hi = c < d ? best[c] + 8 : 8;
            o[b / 2 + j] = (uint8_t)(lo | hi << 4);
        }
    }
    vc->inv4[i] = binv;
    vc->err4[i] = (float)(sqrt(be) * (1 + 1e-5) + 1e-6);
}

static bool code_row(VCache *vc, size_t i, Row *r) {
    Value v = r->vals[vc->col];
    Row *old = vc->rows[i];
    r->refs++; /* (worker threads touch disjoint rows) */
    vc->rows[i] = r;
    if (old) row_unref(old);
    vc->inv[i] = 0; /* (0 marks a row without a usable vector) */
    if (v.type != VT_VECTOR || v.n != vc->dims) return false;
    uint32_t d = vc->dims;
    double ss;
    float mx;
    stat_k(v.u.v, d, &ss, &mx);
    if (!isfinite(ss) || !isfinite(mx)) return false;
    if (!vc->l2 && !(ss > 0)) return false;
    double rn = vc->l2 ? 1.0 : 1.0 / sqrt(ss); /* x·rn is the unit vector */
    double mxn = mx * rn;
    float s = mxn > 0 ? (float)(127.0 / mxn) : 1.0f, inv = 1.0f / s;
    double e2 = code_k(v.u.v, d, (float)(rn * s), rn, inv, vc->codes + i * d, 127);
    vc->inv[i] = inv;
    vc->err[i] = (float)(sqrt(e2) * (1 + 1e-5) + 1e-6);
    if (vc->norm2) vc->norm2[i] = ss;
    if (vc->csum) {
        const int8_t *c = vc->codes + i * d;
        int32_t cs = 0;
        for (uint32_t j = 0; j < d; j++) cs += c[j];
        vc->csum[i] = cs;
    }
    if (vc->pad4) code4_row(vc, i, v.u.v, rn, mxn);
    return true;
}

typedef struct CodeJob {
    VCache *vc;
    const Table *t;
    size_t lo, hi;
    size_t bad;
} CodeJob;

static void *code_run(void *arg) {
    CodeJob *j = arg;
    Row *const *items = j->t->rows.items;
    int col = j->vc->col;
    /* as the f32 scan: row headers 32 rows ahead, vectors 8 ahead */
    enum { PF_ROW = 32, PF_VEC = 8 };
    for (size_t i = j->lo; i < j->hi; i++) {
        if (i + PF_ROW < j->hi) __builtin_prefetch(items[i + PF_ROW]);
        if (i + PF_VEC < j->hi && j->vc->rows[i + PF_VEC] != items[i + PF_VEC]) {
            Value pv = items[i + PF_VEC]->vals[col];
            if (pv.type == VT_VECTOR) {
                const char *pp = (const char *)pv.u.v;
                for (size_t off = 0; off < (size_t)pv.n * sizeof(float); off += 64) __builtin_prefetch(pp + off);
            }
        }
        Row *r = items[i];
        if (j->vc->rows[i] == r) continue; /* coded already */
        if (!code_row(j->vc, i, r)) j->bad++;
    }
    return NULL;
}

static int ncpu(void) {
    long c = sysconf(_SC_NPROCESSORS_ONLN);
    return c < 1 ? 1 : c > 8 ? 8 : (int)c;
}

static void resize(VCache *vc, size_t n) {
    if (n <= vc->cap) return;
    size_t cap = n + n / 4 + 16;
    vc->codes = xrealloc(vc->codes, cap * vc->dims);
    vc->inv = xrealloc(vc->inv, sizeof(float) * cap);
    vc->err = xrealloc(vc->err, sizeof(float) * cap);
    if (vc->l2) vc->norm2 = xrealloc(vc->norm2, sizeof(double) * cap);
    if (use_vnni && vc->dims <= 512) vc->csum = xrealloc(vc->csum, sizeof(int32_t) * cap);
    if (vc->pad4) {
        vc->codes4 = xrealloc(vc->codes4, cap * (vc->pad4 / 2));
        vc->inv4 = xrealloc(vc->inv4, sizeof(float) * cap);
        vc->err4 = xrealloc(vc->err4, sizeof(float) * cap);
    }
    vc->rows = xrealloc(vc->rows, sizeof(Row *) * cap);
    for (size_t i = vc->cap; i < cap; i++) vc->rows[i] = NULL;
    vc->cap = cap;
}

/* Rows that moved or changed are coded again; bad rows are counted. */
static void vc_sync(VCache *vc, const Table *t) {
    size_t n = t->rows.len;
    resize(vc, n);
    for (size_t i = n; i < vc->n; i++) {
        if (vc->rows[i]) row_unref(vc->rows[i]);
        vc->rows[i] = NULL;
    }
    int nt = ncpu();
    if ((size_t)nt > n / 8192) nt = (int)(n / 8192);
    if (nt < 1) nt = 1;
    CodeJob jobs[8];
    pthread_t tid[8];
    bool started[8] = {false};
    for (int k = 0; k < nt; k++) jobs[k] = (CodeJob){vc, t, n * (size_t)k / (size_t)nt, n * (size_t)(k + 1) / (size_t)nt, 0};
    for (int k = 1; k < nt; k++) started[k] = pthread_create(&tid[k], NULL, code_run, &jobs[k]) == 0;
    code_run(&jobs[0]);
    for (int k = 1; k < nt; k++) {
        if (started[k]) pthread_join(tid[k], NULL);
        else code_run(&jobs[k]);
    }
    /* bad rows stay uncoded (rows[i] set): count them all again */
    size_t bad = 0;
    for (size_t i = 0; i < n; i++) {
        Value v = t->rows.items[i]->vals[vc->col];
        if (v.type != VT_VECTOR || v.n != vc->dims || vc->inv[i] == 0) bad++;
    }
    vc->nbad = bad;
    vc->n = n;
    vc->version = t->version;
}

VCache *vcache_peek(Table *t, int col, bool l2) {
    if (col < 0 || col >= t->ncols || t->cols[col].vec_dims <= 0) return NULL;
    uint32_t dims = (uint32_t)t->cols[col].vec_dims;
    for (VCache *vc = t->vcache; vc; vc = vc->next) {
        if (vc->col == col && vc->l2 == l2 && vc->dims == dims) return vcache_get(t, col, l2);
    }
    return NULL;
}

VCache *vcache_get(Table *t, int col, bool l2) {
    if (col < 0 || col >= t->ncols || t->cols[col].vec_dims <= 0 || t->rows.len > UINT32_MAX) return NULL;
    pick();
    uint32_t dims = (uint32_t)t->cols[col].vec_dims;
    VCache *vc = t->vcache;
    while (vc && !(vc->col == col && vc->l2 == l2 && vc->dims == dims)) vc = vc->next;
    if (!vc) {
        vc = xcalloc(1, sizeof *vc);
        vc->col = col;
        vc->l2 = l2;
        vc->dims = dims;
        /* the 4-bit copy: a first pass that reads half the bytes (VNNI
         * kernel; lanes stay exact up to 4096 dims) */
        if (use_vnni && dims <= 4096 && !getenv("MINIDB_SQ8_NO_4BIT")) vc->pad4 = (dims + 127) / 128 * 128;
        vc->version = UINT64_MAX;
        vc->next = t->vcache;
        t->vcache = vc;
    }
    if (vc->version != t->version || vc->n != t->rows.len) vc_sync(vc, t);
    return vc->nbad ? NULL : vc;
}

void vcache_free_all(Table *t) {
    for (VCache *vc = t->vcache, *next; vc; vc = next) {
        next = vc->next;
        free(vc->codes);
        free(vc->inv);
        free(vc->err);
        free(vc->norm2);
        free(vc->csum);
        free(vc->codes4);
        free(vc->inv4);
        free(vc->err4);
        for (size_t i = 0; i < vc->cap; i++) {
            if (vc->rows[i]) row_unref(vc->rows[i]);
        }
        free(vc->rows);
        free(vc);
    }
    t->vcache = NULL;
}

/* ---- bounds ---- */

typedef struct BoundJob {
    const VcQuery *vq;
    const uint32_t *pos;
    size_t lo, hi;
    float *lb, *ub;
} BoundJob;

/* lb ≤ distance(row p, query) ≤ ub from the codes (see vcache.h). */
/* vq: the query in int16 (q, qb), times qinv; eq = |query − q·qinv|;
 * qn2 (l2) = |query|². */
static inline void bound_axn(const VcQuery *vq, double a, double ex, double norm2, float *lb, float *ub) {
    const VCache *vc = vq->vc;
    double eq = vq->eq, qn2 = vq->qn2;
    if (!vc->l2) {
        /* q̂·x̂ = a ± (|x̂ − x̃| + |q̂ − q̃||x̃|), |x̃| ≤ 1 + ex */
        double delta = ex + eq * (1 + ex) + 1e-6;
        *lb = (float)(1 - a - delta - 1e-6);
        *ub = (float)(1 - a + delta + 1e-6);
    } else {
        double xn = sqrt(norm2);
        double delta = sqrt(qn2) * ex + eq * (xn + ex);
        double base = qn2 + norm2;
        double lo2 = base - 2 * (a + delta), hi2 = base - 2 * (a - delta);
        double lo = sqrt(lo2 > 0 ? lo2 : 0), hi = sqrt(hi2 > 0 ? hi2 : 0);
        *lb = (float)(lo * (1 - 1e-6) - 1e-6);
        *ub = (float)(hi * (1 + 1e-6) + 1e-6);
    }
}

static inline void bound_ax(const VcQuery *vq, uint32_t p, double a, double ex, float *lb, float *ub) {
    bound_axn(vq, a, ex, vq->vc->l2 ? vq->vc->norm2[p] : 0, lb, ub);
}

/* a = the codes' dot product with the query (≈ query·x), ex = the row's
 * code error: bounds as above for the int8 codes. */
static inline void bound1(const VcQuery *vq, uint32_t p, float *lb, float *ub) {
    const VCache *vc = vq->vc;
    uint32_t d = vc->dims;
#ifdef HAVE_X86
    if (vq->qb && vc->csum) {
        size_t pad = (d + 63) / 64 * 64;
        double a = (double)dot_vnni_cs(vq->qb, vq->qb + pad, vc->codes + (size_t)p * d, d, vc->csum[p]) *
                   vq->qinv * vc->inv[p];
        bound_ax(vq, p, a, vc->err[p], lb, ub);
        return;
    }
#endif
    double a = (double)dot_q(vq->q, vq->qb, vc->codes + (size_t)p * d, d) * vq->qinv * vc->inv[p];
    bound_ax(vq, p, a, vc->err[p], lb, ub);
}

#ifdef HAVE_X86
/* bound_run for cosine with the VNNI kernel inlined (the scan reads the
 * codes near the memory bandwidth; this trims the work per row). */
VNNI_FN static void bounds_vnni_cos(const BoundJob *j) {
    const VcQuery *vq = j->vq;
    const VCache *vc = vq->vc;
    uint32_t d = vc->dims;
    size_t pad = (d + 63) / 64 * 64;
    const uint8_t *qh = vq->qb, *ql = vq->qb + pad;
    double qinv = vq->qinv, eq = vq->eq;
    for (size_t i = j->lo; i < j->hi; i++) {
        uint32_t p = j->pos[i];
        if (i + 8 < j->hi) __builtin_prefetch(vc->codes + (size_t)j->pos[i + 8] * d);
        double xinv = vc->inv[p], ex = vc->err[p];
        const int8_t *c = vc->codes + (size_t)p * d;
        double a = (double)(vc->csum ? dot_vnni_cs(qh, ql, c, d, vc->csum[p]) : dot_vnni(qh, ql, c, d)) * qinv * xinv;
        double delta = ex + eq * (1 + ex) + 1e-6; /* as bound1 */
        j->lb[i] = (float)(1 - a - delta - 1e-6);
        j->ub[i] = (float)(1 - a + delta + 1e-6);
    }
}
#endif

static void *bound_run(void *arg) {
    BoundJob *j = arg;
    const VCache *vc = j->vq->vc;
    uint32_t d = vc->dims;
#ifdef HAVE_X86
    if (j->vq->qb && !vc->l2 && d <= DOT_BLOCK) {
        bounds_vnni_cos(j);
        return NULL;
    }
#endif
    for (size_t i = j->lo; i < j->hi; i++) {
        uint32_t p = j->pos[i];
        if (i + 8 < j->hi) __builtin_prefetch(vc->codes + (size_t)j->pos[i + 8] * d);
        bound1(j->vq, p, &j->lb[i], &j->ub[i]);
    }
    return NULL;
}

/* The query as int16 codes with their scale and error (NULL if unusable:
 * zero for cosine, wrong size, not finite). Caller frees q->q. */
static bool prep_query(const VCache *vc, const float *q, uint32_t dims, VcQuery *out) {
    if (dims != vc->dims) return false;
    double ss = 0, mx = 0;
    for (uint32_t i = 0; i < dims; i++) ss += (double)q[i] * q[i];
    if (!vc->l2 && !(ss > 0)) return false;
    double norm = vc->l2 ? 1.0 : sqrt(ss);
    for (uint32_t i = 0; i < dims; i++) {
        double a = fabs(q[i] / norm);
        if (a > mx) mx = a;
    }
    if (!isfinite(mx)) return false;
    /* ±32639 = 256·127 + 127: the 4-bit kernel's split into two signed
     * bytes keeps the high one ≤ 127 */
    double s = mx > 0 ? 32639.0 / mx : 1.0, e2 = 0;
    int16_t *qi = xmalloc(sizeof(int16_t) * (dims + 16));
    for (uint32_t i = 0; i < dims; i++) {
        double y = q[i] / norm;
        long v = lrint(y * s);
        if (v > 32639) v = 32639;
        if (v < -32639) v = -32639;
        qi[i] = (int16_t)v;
        double e = y - (double)v / s;
        e2 += e * e;
    }
    uint8_t *qb = NULL;
    if (use_vnni) {
        size_t pad = (dims + 63) / 64 * 64;
        qb = xcalloc(2 * pad, 1);
        for (uint32_t i = 0; i < dims; i++) {
            int v = qi[i] + 32768; /* 256·hi + lo, hi = (q >> 8) + 128 */
            qb[i] = (uint8_t)(v >> 8);
            qb[pad + i] = (uint8_t)(v & 255);
        }
    }
    int8_t *q4 = NULL;
    int64_t qsum = 0;
    if (vc->pad4) {
        q4 = xcalloc(2 * (size_t)vc->pad4, 1);
        for (uint32_t i = 0; i < dims; i++) {
            int l = (int8_t)(uint8_t)(qi[i] & 255); /* the low byte as signed: q − l is a multiple of 256 */
            q4[i] = (int8_t)((qi[i] - l) / 256);
            q4[vc->pad4 + i] = (int8_t)l;
            qsum += qi[i];
        }
    }
    *out = (VcQuery){vc, qi, qb, q4, qsum, 1.0 / s, sqrt(e2) * (1 + 1e-6) + 1e-9, ss};
    return true;
}

bool vcache_query(const VCache *vc, const float *q, uint32_t dims, VcQuery *out) {
    return prep_query(vc, q, dims, out);
}

void vcache_query_free(VcQuery *vq) {
    free(vq->q);
    free(vq->qb);
    free(vq->q4);
    vq->q = NULL;
    vq->qb = NULL;
    vq->q4 = NULL;
}

void vcache_bound(const VcQuery *vq, uint32_t pos, float *lb, float *ub) { bound1(vq, pos, lb, ub); }

void vcache_row(const VCache *vc, uint32_t pos, VcRow *out) {
    out->codes = vc->codes + (size_t)pos * vc->dims;
    out->inv = vc->inv[pos];
    out->err = vc->err[pos];
    out->csum = vc->csum ? vc->csum[pos] : 0;
    out->norm2 = vc->l2 ? vc->norm2[pos] : 0;
}

void vcache_bound_copy(const VcQuery *vq, const int8_t *codes, const VcRow *r, float *lb, float *ub) {
    const VCache *vc = vq->vc;
    uint32_t d = vc->dims;
#ifdef HAVE_X86
    if (vq->qb && vc->csum) {
        size_t pad = (d + 63) / 64 * 64;
        double a = (double)dot_vnni_cs(vq->qb, vq->qb + pad, codes, d, r->csum) * vq->qinv * r->inv;
        bound_axn(vq, a, r->err, r->norm2, lb, ub);
        return;
    }
#endif
    double a = (double)dot_q(vq->q, vq->qb, codes, d) * vq->qinv * r->inv;
    bound_axn(vq, a, r->err, r->norm2, lb, ub);
}

const void *vcache_codes(const VCache *vc, uint32_t pos) { return vc->codes + (size_t)pos * vc->dims; }

void vcache_prefetch(const VCache *vc, uint32_t pos) {
    const char *c = (const char *)(vc->codes + (size_t)pos * vc->dims);
    for (uint32_t o = 0; o < vc->dims; o += 64) __builtin_prefetch(c + o);
    __builtin_prefetch(c + vc->dims - 1);
    __builtin_prefetch(&vc->inv[pos]);
    __builtin_prefetch(&vc->err[pos]);
    if (vc->csum) __builtin_prefetch(&vc->csum[pos]);
}

bool vcache_bounds(const VCache *vc, const float *q, uint32_t dims, const uint32_t *pos, size_t m, float *lb,
                   float *ub) {
    VcQuery vq;
    if (!prep_query(vc, q, dims, &vq)) return false;
    int nt = ncpu();
    if ((size_t)nt > m / 16384) nt = (int)(m / 16384);
    if (nt < 1) nt = 1;
    BoundJob jobs[8];
    pthread_t tid[8];
    bool started[8] = {false};
    for (int k = 0; k < nt; k++) {
        jobs[k] = (BoundJob){&vq, pos, m * (size_t)k / (size_t)nt, m * (size_t)(k + 1) / (size_t)nt, lb, ub};
    }
    for (int k = 1; k < nt; k++) started[k] = pthread_create(&tid[k], NULL, bound_run, &jobs[k]) == 0;
    bound_run(&jobs[0]);
    for (int k = 1; k < nt; k++) {
        if (started[k]) pthread_join(tid[k], NULL);
        else bound_run(&jobs[k]);
    }
    vcache_query_free(&vq);
    return true;
}

/* ---- top-k candidates ---- */

/* Max-heap of the k smallest upper bounds seen. */
static void fheap_down(float *h, size_t n, size_t i) {
    for (;;) {
        size_t l = 2 * i + 1, r = l + 1, m = i;
        if (l < n && h[l] > h[m]) m = l;
        if (r < n && h[r] > h[m]) m = r;
        if (m == i) return;
        float t = h[i];
        h[i] = h[m];
        h[m] = t;
        i = m;
    }
}

static void fheap_up(float *h, size_t i) {
    while (i > 0 && h[(i - 1) / 2] < h[i]) {
        float t = h[i];
        h[i] = h[(i - 1) / 2];
        h[(i - 1) / 2] = t;
        i = (i - 1) / 2;
    }
}

/* One thread's share: int8 bounds of pos[lo … hi), the k smallest upper
 * bounds in heap, and every index whose lower bound reaches the running
 * k-th upper bound (a superset of the final cut). With the 4-bit copy
 * (four), rows go in blocks: a row whose 4-bit lower bound is above the
 * running k-th int8 upper bound cannot be among the k nearest and is
 * skipped; only the others are read in int8. When a block keeps more
 * than a quarter of its rows (a query about as far from all rows: the
 * 4-bit pass then costs more than it saves), the next blocks go
 * straight to int8: 1, 2, 4 … 64 blocks while that repeats. */
typedef struct CandJob {
    const VcQuery *vq;
    const uint32_t *pos;
    size_t lo, hi, k;
    bool four;
    float *heap;
    size_t nh;
    uint32_t *ci; /* candidates: indexes into pos, with their lower bounds */
    float *cl;
    size_t nc, cc;
    size_t n4, kept4; /* rows tested in 4-bit, and how many of them went on */
} CandJob;

static inline void cand_add(CandJob *j, size_t i, float lb, float ub) {
    if (j->nh < j->k) {
        j->heap[j->nh] = ub;
        fheap_up(j->heap, j->nh++);
    } else if (ub < j->heap[0]) {
        j->heap[0] = ub;
        fheap_down(j->heap, j->k, 0);
    }
    if (j->nh == j->k && lb > j->heap[0]) return;
    if (j->nc == j->cc) {
        j->cc = j->cc ? 2 * j->cc : 1024;
        j->ci = xrealloc(j->ci, sizeof(uint32_t) * j->cc);
        j->cl = xrealloc(j->cl, sizeof(float) * j->cc);
    }
    j->ci[j->nc] = (uint32_t)i;
    j->cl[j->nc++] = lb;
}

enum { CAND_BLOCK = 1024, CAND_REST = 64 };

#ifdef HAVE_X86
/* The lower bounds of 16 rows (pos[0 … 16)) from their 4-bit dot
 * products s, as bound_axn computes them (the same operations in the
 * same order, in doubles, then rounded to float), compared with cut:
 * bit r set when row r's lb ≤ cut. */
VNNI_FN static inline __mmask16 four_lb16(const VcQuery *vq, const uint32_t *pos, __m512i s, float cut) {
    const VCache *vc = vq->vc;
    __m512i pv = _mm512_loadu_si512((const void *)pos);
    __m512 iv = _mm512_i32gather_ps(pv, vc->inv4, 4), ev = _mm512_i32gather_ps(pv, vc->err4, 4);
    const __m512d one = _mm512_set1_pd(1.0), tiny = _mm512_set1_pd(1e-6), cutv = _mm512_set1_pd((double)cut);
    const __m512d corr = _mm512_set1_pd(8.0 * (double)vq->qsum), qinv = _mm512_set1_pd(vq->qinv);
    const __m512d eq = _mm512_set1_pd(vq->eq);
    __mmask16 m = 0;
    for (int h = 0; h < 2; h++) {
        __m256i s8 = h ? _mm512_extracti64x4_epi64(s, 1) : _mm512_castsi512_si256(s);
        __m256 i8 = h ? _mm256_castpd_ps(_mm512_extractf64x4_pd(_mm512_castps_pd(iv), 1)) : _mm512_castps512_ps256(iv);
        __m256 e8 = h ? _mm256_castpd_ps(_mm512_extractf64x4_pd(_mm512_castps_pd(ev), 1)) : _mm512_castps512_ps256(ev);
        __m512d a = _mm512_mul_pd(_mm512_mul_pd(_mm512_sub_pd(_mm512_cvtepi32_pd(s8), corr), qinv), _mm512_cvtps_pd(i8));
        __m512d ex = _mm512_cvtps_pd(e8), lb;
        if (!vc->l2) {
            __m512d delta = _mm512_add_pd(_mm512_add_pd(ex, _mm512_mul_pd(eq, _mm512_add_pd(one, ex))), tiny);
            lb = _mm512_sub_pd(_mm512_sub_pd(_mm512_sub_pd(one, a), delta), tiny);
        } else {
            __m256i p8 = h ? _mm512_extracti64x4_epi64(pv, 1) : _mm512_castsi512_si256(pv);
            __m512d norm2 = _mm512_i32gather_pd(p8, vc->norm2, 8), qn2 = _mm512_set1_pd(vq->qn2);
            __m512d delta = _mm512_add_pd(_mm512_mul_pd(_mm512_set1_pd(sqrt(vq->qn2)), ex),
                                          _mm512_mul_pd(eq, _mm512_add_pd(_mm512_sqrt_pd(norm2), ex)));
            __m512d lo2 = _mm512_sub_pd(_mm512_add_pd(qn2, norm2),
                                        _mm512_mul_pd(_mm512_set1_pd(2.0), _mm512_add_pd(a, delta)));
            __m512d lo = _mm512_sqrt_pd(_mm512_max_pd(lo2, _mm512_setzero_pd())); /* (NaN → 0, as bound_axn) */
            lb = _mm512_sub_pd(_mm512_mul_pd(lo, _mm512_set1_pd(1 - 1e-6)), tiny);
        }
        __m512d lbf = _mm512_cvtps_pd(_mm512_cvtpd_ps(lb)); /* bound_axn's float */
        m |= (__mmask16)((unsigned)_mm512_cmp_pd_mask(lbf, cutv, _CMP_LE_OQ) << (8 * h));
    }
    return m;
}

/* Indexes i in [b, e) whose 4-bit lower bound reaches the running cut,
 * into surv; returns how many: 16 rows at a time (sum16_epi32,
 * four_lb16), the rest one by one. */
VNNI_FN static size_t four_block(CandJob *j, size_t b, size_t e, uint32_t *surv) {
    const VcQuery *vq = j->vq;
    const VCache *vc = vq->vc;
    size_t row = vc->pad4 / 2, ns = 0;
    uint32_t nb = vc->pad4 / 128;
    const int8_t *qh = vq->q4, *ql = vq->q4 + vc->pad4;
    double qinv = vq->qinv, corr = 8.0 * (double)vq->qsum;
    bool full = j->nh == j->k;
    float cut = full ? j->heap[0] : INFINITY;
    size_t i = b;
    for (; i + 16 <= e; i += 16) {
        __m512i v[16];
        for (int r = 0; r < 16; r++) {
            if (i + r + 16 < j->hi) __builtin_prefetch(vc->codes4 + (size_t)j->pos[i + r + 16] * row);
            v[r] = dot4_lanes(qh, ql, vc->codes4 + (size_t)j->pos[i + r] * row, nb);
        }
        __mmask16 m = four_lb16(vq, j->pos + i, sum16_epi32(v), cut);
        __m512i idx = _mm512_add_epi32(_mm512_set1_epi32((int)i),
                                       _mm512_setr_epi32(0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15));
        _mm512_mask_compressstoreu_epi32(surv + ns, m, idx);
        ns += (size_t)__builtin_popcount(m);
    }
    for (; i < e; i++) {
        uint32_t p = j->pos[i];
        if (i + 8 < j->hi) __builtin_prefetch(vc->codes4 + (size_t)j->pos[i + 8] * row);
        double a = ((double)dot4_vnni(qh, ql, vc->codes4 + (size_t)p * row, nb) - corr) * qinv * vc->inv4[p];
        float lb, ub;
        bound_ax(vq, p, a, vc->err4[p], &lb, &ub);
        if (lb <= cut) surv[ns++] = (uint32_t)i;
    }
    return ns;
}
#endif

static void *cand_run(void *arg) {
    CandJob *j = arg;
    const VCache *vc = j->vq->vc;
    uint32_t d = vc->dims;
    uint32_t surv[CAND_BLOCK];
    int rest = 0, wait = 1; /* blocks left without 4-bit; the next such pause */
    for (size_t b = j->lo; b < j->hi; b += CAND_BLOCK) {
        size_t e = b + CAND_BLOCK < j->hi ? b + CAND_BLOCK : j->hi;
#ifdef HAVE_X86
        if (j->four && rest == 0) {
            bool full = j->nh == j->k; /* (before: no cut yet, nothing to judge by) */
            size_t ns = four_block(j, b, e, surv);
            j->n4 += e - b;
            j->kept4 += ns;
            if (full && ns * 4 > e - b) { /* pauses double while it keeps failing */
                rest = wait;
                wait = wait < CAND_REST ? 2 * wait : CAND_REST;
            } else if (full) {
                wait = 1;
            }
            for (size_t s = 0; s < ns; s++) {
                uint32_t p = j->pos[surv[s]];
                if (s + 4 < ns) { /* every line of the row: survivors are scattered, so the
                                   * hardware prefetcher does not stream them */
                    const char *pc = (const char *)(vc->codes + (size_t)j->pos[surv[s + 4]] * d);
                    for (uint32_t o = 0; o < d; o += 64) __builtin_prefetch(pc + o);
                }
                float lb, ub;
                bound1(j->vq, p, &lb, &ub);
                cand_add(j, surv[s], lb, ub);
            }
            continue;
        }
#endif
        if (rest > 0) rest--;
        for (size_t i = b; i < e; i++) {
            uint32_t p = j->pos[i];
            if (i + 8 < j->hi) __builtin_prefetch(vc->codes + (size_t)j->pos[i + 8] * d);
            float lb, ub;
            bound1(j->vq, p, &lb, &ub);
            cand_add(j, i, lb, ub);
        }
    }
    return NULL;
}

static int cmp_float(const void *a, const void *b) {
    float x = *(const float *)a, y = *(const float *)b;
    return x < y ? -1 : x > y;
}

/* The pass over pos[0 … m): the indexes i whose lower bound is at most
 * the k-th smallest upper bound, in order, into out (returns how many). */
static size_t cand_pass(const VcQuery *vq, const uint32_t *pos, size_t m, size_t k, bool four, uint32_t *out,
                        size_t *n4, size_t *kept4) {
    int nt = ncpu();
    if ((size_t)nt > m / 16384) nt = (int)(m / 16384);
    if (nt < 1) nt = 1;
    CandJob jobs[8];
    pthread_t tid[8];
    bool started[8] = {false};
    float *heaps = xmalloc(sizeof(float) * k * (size_t)nt);
    for (int t = 0; t < nt; t++) {
        jobs[t] = (CandJob){vq, pos, m * (size_t)t / (size_t)nt, m * (size_t)(t + 1) / (size_t)nt, k, four,
                            heaps + k * (size_t)t, 0, NULL, NULL, 0, 0, 0, 0};
    }
    for (int t = 1; t < nt; t++) started[t] = pthread_create(&tid[t], NULL, cand_run, &jobs[t]) == 0;
    cand_run(&jobs[0]);
    for (int t = 1; t < nt; t++) {
        if (started[t]) pthread_join(tid[t], NULL);
        else cand_run(&jobs[t]);
    }
    /* the k-th smallest upper bound of all: the k smallest of each share
     * hold it */
    size_t nall = 0;
    for (int t = 0; t < nt; t++) {
        memmove(heaps + nall, jobs[t].heap, sizeof(float) * jobs[t].nh);
        nall += jobs[t].nh;
    }
    qsort(heaps, nall, sizeof(float), cmp_float);
    float cut = nall >= k ? heaps[k - 1] : INFINITY;
    size_t n = 0;
    *n4 = *kept4 = 0;
    for (int t = 0; t < nt; t++) {
        *n4 += jobs[t].n4;
        *kept4 += jobs[t].kept4;
        for (size_t c = 0; c < jobs[t].nc; c++) {
            if (jobs[t].cl[c] <= cut) out[n++] = jobs[t].ci[c];
        }
        free(jobs[t].ci);
        free(jobs[t].cl);
    }
    free(heaps);
    return n;
}

size_t vcache_candidates(const VCache *vc, const float *q, uint32_t dims, const uint32_t *pos, size_t m, size_t k,
                         uint32_t *out, size_t *n4, size_t *kept4) {
    VcQuery vq;
    *n4 = *kept4 = 0;
    if (k == 0 || k >= m || !prep_query(vc, q, dims, &vq)) return (size_t)-1;
    uint32_t *idx = xmalloc(sizeof(uint32_t) * (m + 1));
    /* (a few thousand rows: the 4-bit pass cannot cut deep before its cut is set) */
    size_t n = cand_pass(&vq, pos, m, k, vq.q4 != NULL && m >= 8192, idx, n4, kept4);
    for (size_t i = 0; i < n; i++) out[i] = pos[idx[i]];
    free(idx);
    vcache_query_free(&vq);
    return n;
}
