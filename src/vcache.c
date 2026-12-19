/* Compact int8 copies of vector columns with exact error bounds: see
 * vcache.h. */
#include "vcache.h"

#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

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
    size_t n, cap;
    int8_t *codes;     /* n × dims */
    float *inv;        /* per row: the codes times inv give the vector */
    float *err;        /* per row: |x − codes·inv| (rounded up) */
    double *norm2;     /* l2: |x|² */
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
#endif

static int64_t (*dot)(const int16_t *, const int8_t *, uint32_t) = NULL;

/* The kernels sum int32 lanes; more than DOT_BLOCK dims could overflow
 * them (2·32767·127 per step), so long vectors go in blocks. */
enum { DOT_BLOCK = 4096 };

static int64_t dot_long(const int16_t *q, const int8_t *c, uint32_t n) {
    if (n <= DOT_BLOCK) return dot(q, c, n);
    int64_t s = 0;
    for (uint32_t o = 0; o < n; o += DOT_BLOCK) s += dot(q + o, c + o, n - o < DOT_BLOCK ? n - o : DOT_BLOCK);
    return s;
}

/* ---- coding rows ---- */

/* Coding one vector runs in two kernels: stat (|x|² in doubles, max |x_j|)
 * and code (the int8 codes for factor f, and |x·rn − codes·inv|²). Any
 * rounding inside them only moves the error a little: the error is
 * measured on the codes actually stored, in doubles, against x·rn with
 * rn = 1/|x| from the double |x|², so the bounds stay rigorous. */
static void stat_scalar(const float *x, uint32_t d, double *ss, float *mx) {
    double s = 0;
    float m = 0;
    for (uint32_t j = 0; j < d; j++) {
        s += (double)x[j] * x[j];
        float a = fabsf(x[j]);
        m = a > m ? a : m;
    }
    *ss = s;
    *mx = m;
}

static double code_scalar(const float *x, uint32_t d, float f, double rn, double inv, int8_t *c) {
    double e2 = 0;
    for (uint32_t j = 0; j < d; j++) {
        float t = x[j] * f;
        int q = (int)(t + (t >= 0 ? 0.5f : -0.5f));
        q = q > 127 ? 127 : q < -127 ? -127 : q;
        c[j] = (int8_t)q;
        double e = (double)x[j] * rn - (double)q * inv;
        e2 += e * e;
    }
    return e2;
}

#ifdef HAVE_X86
__attribute__((target("avx2,fma"))) static void stat_avx2(const float *x, uint32_t d, double *ss, float *mx) {
    __m256d s0 = _mm256_setzero_pd(), s1 = s0;
    __m256 m = _mm256_setzero_ps();
    const __m256 absmask = _mm256_castsi256_ps(_mm256_set1_epi32(0x7fffffff));
    uint32_t j = 0;
    for (; j + 8 <= d; j += 8) {
        __m256 v = _mm256_loadu_ps(x + j);
        __m256d lo = _mm256_cvtps_pd(_mm256_castps256_ps128(v)), hi = _mm256_cvtps_pd(_mm256_extractf128_ps(v, 1));
        s0 = _mm256_fmadd_pd(lo, lo, s0);
        s1 = _mm256_fmadd_pd(hi, hi, s1);
        m = _mm256_max_ps(_mm256_and_ps(v, absmask), m); /* (a NaN is skipped here; |x|² catches it) */
    }
    double t[4];
    float mm[8];
    _mm256_storeu_pd(t, _mm256_add_pd(s0, s1));
    _mm256_storeu_ps(mm, m);
    double rs;
    float rm;
    stat_scalar(x + j, d - j, &rs, &rm);
    for (int l = 0; l < 8; l++) rm = mm[l] > rm ? mm[l] : rm;
    *ss = t[0] + t[1] + t[2] + t[3] + rs;
    *mx = rm;
}

__attribute__((target("avx2,fma"))) static double code_avx2(const float *x, uint32_t d, float f, double rn, double inv,
                                                           int8_t *c) {
    const __m256 vf = _mm256_set1_ps(f), hi = _mm256_set1_ps(127.0f), lo = _mm256_set1_ps(-127.0f);
    const __m256d vrn = _mm256_set1_pd(rn), vinv = _mm256_set1_pd(inv);
    __m256d e0 = _mm256_setzero_pd(), e1 = e0;
    uint32_t j = 0;
    for (; j + 8 <= d; j += 8) {
        __m256 v = _mm256_loadu_ps(x + j);
        __m256i q = _mm256_cvtps_epi32(_mm256_min_ps(_mm256_max_ps(_mm256_mul_ps(v, vf), lo), hi));
        __m128i ql = _mm256_castsi256_si128(q), qh = _mm256_extracti128_si256(q, 1);
        __m128i q16 = _mm_packs_epi32(ql, qh);
        _mm_storel_epi64((__m128i *)(c + j), _mm_packs_epi16(q16, q16));
        __m256d xl = _mm256_cvtps_pd(_mm256_castps256_ps128(v)), xh = _mm256_cvtps_pd(_mm256_extractf128_ps(v, 1));
        __m256d dl = _mm256_fnmadd_pd(_mm256_cvtepi32_pd(ql), vinv, _mm256_mul_pd(xl, vrn));
        __m256d dh = _mm256_fnmadd_pd(_mm256_cvtepi32_pd(qh), vinv, _mm256_mul_pd(xh, vrn));
        e0 = _mm256_fmadd_pd(dl, dl, e0);
        e1 = _mm256_fmadd_pd(dh, dh, e1);
    }
    double t[4];
    _mm256_storeu_pd(t, _mm256_add_pd(e0, e1));
    return t[0] + t[1] + t[2] + t[3] + code_scalar(x + j, d - j, f, rn, inv, c + j);
}
#endif

static void (*stat_k)(const float *, uint32_t, double *, float *) = NULL;
static double (*code_k)(const float *, uint32_t, float, double, double, int8_t *) = NULL;

/* Codes row r's vector at position i; false if it has none usable. */
static void pick(void) {
    if (dot) return;
    dot = dot_scalar;
    stat_k = stat_scalar;
    code_k = code_scalar;
#ifdef HAVE_X86
    if (__builtin_cpu_supports("avx2") && __builtin_cpu_supports("fma")) {
        dot = dot_avx2;
        stat_k = stat_avx2;
        code_k = code_avx2;
    }
    if (__builtin_cpu_supports("avx512bw") && !getenv("MINIDB_SQ8_AVX2")) dot = dot_avx512;
#endif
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
    double e2 = code_k(v.u.v, d, (float)(rn * s), rn, inv, vc->codes + i * d);
    vc->inv[i] = inv;
    vc->err[i] = (float)(sqrt(e2) * (1 + 1e-5) + 1e-6);
    if (vc->norm2) vc->norm2[i] = ss;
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
    const VCache *vc;
    const int16_t *q;   /* the query in int16 */
    double qinv;        /* … times qinv */
    double eq;          /* |query − q·qinv| */
    double qn2;         /* l2: |query|² */
    const uint32_t *pos;
    size_t lo, hi;
    float *lb, *ub;
} BoundJob;

/* lb ≤ distance(row p, query) ≤ ub from the codes (see vcache.h). */
static inline void bound1(const VCache *vc, const int16_t *q, double qinv, double eq, double qn2, uint32_t p, float *lb,
                          float *ub) {
    uint32_t d = vc->dims;
    double xinv = vc->inv[p], ex = vc->err[p];
    double a = (double)dot_long(q, vc->codes + (size_t)p * d, d) * qinv * xinv;
    if (!vc->l2) {
        /* q̂·x̂ = a ± (|x̂ − x̃| + |q̂ − q̃||x̃|), |x̃| ≤ 1 + ex */
        double delta = ex + eq * (1 + ex) + 1e-6;
        *lb = (float)(1 - a - delta - 1e-6);
        *ub = (float)(1 - a + delta + 1e-6);
    } else {
        double xn = sqrt(vc->norm2[p]);
        double delta = sqrt(qn2) * ex + eq * (xn + ex);
        double base = qn2 + vc->norm2[p];
        double lo2 = base - 2 * (a + delta), hi2 = base - 2 * (a - delta);
        double lo = sqrt(lo2 > 0 ? lo2 : 0), hi = sqrt(hi2 > 0 ? hi2 : 0);
        *lb = (float)(lo * (1 - 1e-6) - 1e-6);
        *ub = (float)(hi * (1 + 1e-6) + 1e-6);
    }
}

static void *bound_run(void *arg) {
    BoundJob *j = arg;
    const VCache *vc = j->vc;
    uint32_t d = vc->dims;
    for (size_t i = j->lo; i < j->hi; i++) {
        uint32_t p = j->pos[i];
        if (i + 8 < j->hi) __builtin_prefetch(vc->codes + (size_t)j->pos[i + 8] * d);
        bound1(vc, j->q, j->qinv, j->eq, j->qn2, p, &j->lb[i], &j->ub[i]);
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
    double s = mx > 0 ? 32767.0 / mx : 1.0, e2 = 0;
    int16_t *qi = xmalloc(sizeof(int16_t) * (dims + 16));
    for (uint32_t i = 0; i < dims; i++) {
        double y = q[i] / norm;
        long v = lrint(y * s);
        if (v > 32767) v = 32767;
        if (v < -32767) v = -32767;
        qi[i] = (int16_t)v;
        double e = y - (double)v / s;
        e2 += e * e;
    }
    *out = (VcQuery){vc, qi, 1.0 / s, sqrt(e2) * (1 + 1e-6) + 1e-9, ss};
    return true;
}

bool vcache_query(const VCache *vc, const float *q, uint32_t dims, VcQuery *out) {
    return prep_query(vc, q, dims, out);
}

void vcache_query_free(VcQuery *vq) {
    free(vq->q);
    vq->q = NULL;
}

void vcache_bound(const VcQuery *vq, uint32_t pos, float *lb, float *ub) {
    bound1(vq->vc, vq->q, vq->qinv, vq->eq, vq->qn2, pos, lb, ub);
}

const void *vcache_codes(const VCache *vc, uint32_t pos) { return vc->codes + (size_t)pos * vc->dims; }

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
        jobs[k] = (BoundJob){vc, vq.q, vq.qinv, vq.eq, vq.qn2, pos, m * (size_t)k / (size_t)nt,
                             m * (size_t)(k + 1) / (size_t)nt, lb, ub};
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
