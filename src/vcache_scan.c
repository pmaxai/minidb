/* Query bounds and top-k candidate passes over the int8 / 4-bit copies:
 * see vcache.h. */
#include "vcache_int.h"
#include "threads.h"

#include <pthread.h>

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
    if (vc_use_vnni) {
        size_t pad = (dims + 63) / 64 * 64;
        qb = xcalloc(2 * pad, 1);
        for (uint32_t i = 0; i < dims; i++) {
            int v = qi[i] + 32768; /* 256·hi + lo, hi = (q >> 8) + 128 */
            qb[i] = (uint8_t)(v >> 8);
            qb[pad + i] = (uint8_t)(v & 255);
        }
    }
#ifdef HAVE_NEON
    if (neon_has_sdot()) { /* q = 256·hi + lo, both signed (neon_dot_split) */
        size_t pad = (dims + 63) / 64 * 64;
        qb = xcalloc(2 * pad, 1);
        for (uint32_t i = 0; i < dims; i++) {
            int l = (int8_t)(uint8_t)(qi[i] & 255);
            ((int8_t *)qb)[i] = (int8_t)((qi[i] - l) / 256);
            ((int8_t *)qb)[pad + i] = (int8_t)l;
        }
    }
#endif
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

bool vcache_query_in(const VCache *vc, const float *q, uint32_t dims, Arena *a, VcQuery *out) {
    VcQuery vq;
    if (!prep_query(vc, q, dims, &vq)) return false;
    *out = vq;
    const size_t pad = (dims + 63) / 64 * 64;
    out->q = memcpy(arena_alloc_raw(a, sizeof *vq.q * (dims + 16)), vq.q, sizeof *vq.q * dims);
    memset(out->q + dims, 0, sizeof *vq.q * 16);
    if (vq.qb) out->qb = memcpy(arena_alloc_raw(a, 2 * pad), vq.qb, 2 * pad);
    if (vq.q4) out->q4 = memcpy(arena_alloc_raw(a, 2 * (size_t)vc->pad4), vq.q4, 2 * (size_t)vc->pad4);
    vcache_query_free(&vq);
    return true;
}

void vcache_query_free(VcQuery *vq) {
    free(vq->q);
    free(vq->qb);
    free(vq->q4);
    vq->q = NULL;
    vq->qb = NULL;
    vq->q4 = NULL;
}

void vcache_bound(const VcQuery *vq, uint32_t pos, float *lb, float *ub) {
    bound1(vq, slots_at(&vq->vc->slots, pos), lb, ub);
}

void vcache_row(const VCache *vc, uint32_t pos, VcRow *out) {
    pos = slots_at(&vc->slots, pos);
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

/* query·x = a + query·e + (query − q̃)·x̃ with e = x − x̃ (x̃: the codes times
 * inv, q̃: the query's int16 codes times qinv); query·e = along·t ± across·ep
 * (ep: the length of e across the direction, t its part along); |e| ≤ ep +
 * |t|. The products `along` and t come from floats: their rounding is some
 * millionths of the lengths they are parts of (3e-5 at most). */
static inline void bound_centred(const VcQuery *vq, double a, double ep, double t, double along, double across,
                                 double slack, double norm2, float *lb, float *ub) {
    const VCache *vc = vq->vc;
    const double eq = vq->eq, ex = ep + fabs(t), mid = a + along * t;
    if (!vc->l2) {
        const double delta = across * ep + slack + 3e-5 * fabs(t) + eq * (1 + ex) + 1e-6;
        *lb = (float)(1 - mid - delta - 1e-6);
        *ub = (float)(1 - mid + delta + 1e-6);
    } else {
        const double qn2 = vq->qn2, xn = sqrt(norm2);
        const double delta = across * ep + slack + 3e-5 * sqrt(qn2) * fabs(t) + eq * (xn + ex);
        const double base = qn2 + norm2;
        const double lo2 = base - 2 * (mid + delta), hi2 = base - 2 * (mid - delta);
        const double lo = sqrt(lo2 > 0 ? lo2 : 0), hi = sqrt(hi2 > 0 ? hi2 : 0);
        *lb = (float)(lo * (1 - 1e-6) - 1e-6);
        *ub = (float)(hi * (1 + 1e-6) + 1e-6);
    }
}

void vcache_bound_centred(const VcQuery *vq, const int8_t *codes, const VcRow *r, double t, double along, double across,
                          double slack, float *lb, float *ub) {
    const VCache *vc = vq->vc;
    uint32_t d = vc->dims;
#ifdef HAVE_X86
    if (vq->qb && vc->csum) {
        size_t pad = (d + 63) / 64 * 64;
        double a = (double)dot_vnni_cs(vq->qb, vq->qb + pad, codes, d, r->csum) * vq->qinv * r->inv;
        bound_centred(vq, a, r->err, t, along, across, slack, r->norm2, lb, ub);
        return;
    }
#endif
    double a = (double)dot_q(vq->q, vq->qb, codes, d) * vq->qinv * r->inv;
    bound_centred(vq, a, r->err, t, along, across, slack, r->norm2, lb, ub);
}

const void *vcache_codes(const VCache *vc, uint32_t pos) { return vc->codes + (size_t)slots_at(&vc->slots, pos) * vc->dims; }

void vcache_prefetch(const VCache *vc, uint32_t pos) {
    pos = slots_at(&vc->slots, pos);
    const char *c = (const char *)(vc->codes + (size_t)pos * vc->dims);
    for (uint32_t o = 0; o < vc->dims; o += 64) __builtin_prefetch(c + o);
    __builtin_prefetch(c + vc->dims - 1);
    __builtin_prefetch(&vc->inv[pos]);
    __builtin_prefetch(&vc->err[pos]);
    if (vc->csum) __builtin_prefetch(&vc->csum[pos]);
}

/* The slots of the rows at pos[0 … m): pos itself, or in *mem (to be freed). */
static const uint32_t *in_slots(const VCache *vc, const uint32_t *pos, size_t m, uint32_t **mem) {
    *mem = NULL;
    if (!vc->slots.dead.len) return pos;
    *mem = xmalloc(sizeof(uint32_t) * (m + 1));
    slots_from_positions(&vc->slots, pos, m, *mem);
    return *mem;
}

size_t vcache_split(const VCache *vc, uint32_t *pos, size_t m, uint32_t *none) {
    size_t o = 0, k = 0;
    uint32_t *mem;
    const uint32_t *slot = in_slots(vc, pos, m, &mem);
    for (size_t i = 0; i < m; i++) {
        const uint32_t p = pos[i];
        if (vc->inv[slot[i]] != 0) pos[o++] = p;
        else none[k++] = p;
    }
    free(mem);
    return o;
}

bool vcache_bounds(const VCache *vc, const float *q, uint32_t dims, const uint32_t *pos, size_t m, float *lb,
                   float *ub) {
    VcQuery vq;
    if (!prep_query(vc, q, dims, &vq)) return false;
    vcache_bounds_by(&vq, pos, m, lb, ub);
    vcache_query_free(&vq);
    return true;
}

void vcache_bounds_by(const VcQuery *vq, const uint32_t *pos, size_t m, float *lb, float *ub) {
    uint32_t *mem;
    pos = in_slots(vq->vc, pos, m, &mem);
    int nt = vc_ncpu();
    if ((size_t)nt > m / 16384) nt = (int)(m / 16384);
    if (nt < 1) nt = 1;
    BoundJob *jobs = xmalloc(sizeof *jobs * (size_t)nt);
    for (int k = 0; k < nt; k++) {
        jobs[k] = (BoundJob){vq, pos, m * (size_t)k / (size_t)nt, m * (size_t)(k + 1) / (size_t)nt, lb, ub};
    }
    threads_run(jobs, sizeof *jobs, nt, bound_run);
    free(jobs);
    free(mem);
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
    bool four, fixed; /* fixed: the cut is given (k is 1), not the least that the rows give */
    float *heap;
    size_t nh;
    uint32_t *ci; /* candidates: indexes into pos, with their lower bounds */
    float *cl;
    size_t nc, cc;
    size_t n4, kept4; /* rows tested in 4-bit, and how many of them went on */
    THREADS_APART;
} CandJob;

static inline void cand_add(CandJob *j, size_t i, float lb, float ub) {
    if (j->fixed) {
        /* (nothing nearer to be learned) */
    } else if (j->nh < j->k) {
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

/* Every line of a row read soon, also when rows follow each other: the
 * processor's own prefetching keeps up badly here (exact top 10 over
 * 200,000 x 384: 2.6 -> 2.4 ms, far queries 4.3 -> 3.0). */
static inline void row_ahead(const void *codes, size_t n) {
    for (size_t o = 0; o < n; o += 64) __builtin_prefetch((const char *)codes + o);
}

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
            if (i + r + 8 < j->hi) row_ahead(vc->codes4 + (size_t)j->pos[i + r + 8] * row, row);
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
#ifdef HAVE_X86
    uint32_t surv[CAND_BLOCK];
    int rest = 0, wait = 1; /* blocks left without 4-bit; the next such pause */
#endif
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
                if (s + 4 < ns) row_ahead(vc->codes + (size_t)j->pos[surv[s + 4]] * d, d);
                float lb, ub;
                bound1(j->vq, p, &lb, &ub);
                cand_add(j, surv[s], lb, ub);
            }
            continue;
        }
        if (rest > 0) rest--;
#endif
        for (size_t i = b; i < e; i++) {
            uint32_t p = j->pos[i];
            if (i + 8 < j->hi) row_ahead(vc->codes + (size_t)j->pos[i + 8] * d, d);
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
 * the k-th smallest upper bound (below, if not NULL), in order, into out
 * (returns how many). */
static size_t cand_pass(const VcQuery *vq, const uint32_t *pos, size_t m, size_t k, const float *below, bool four, uint32_t *out,
                        size_t *n4, size_t *kept4) {
    int nt = vc_ncpu();
    if ((size_t)nt > m / 16384) nt = (int)(m / 16384);
    if (nt < 1) nt = 1;
    CandJob *jobs = xmalloc(sizeof *jobs * (size_t)nt);
    float *heaps = xmalloc(sizeof(float) * k * (size_t)nt);
    for (int t = 0; t < nt; t++) {
        jobs[t] = (CandJob){.vq = vq, .pos = pos, .lo = m * (size_t)t / (size_t)nt, .hi = m * (size_t)(t + 1) / (size_t)nt, .k = k, .four = four, .fixed = below != NULL,
                            .heap = heaps + k * (size_t)t};
        if (below) jobs[t].heap[jobs[t].nh++] = *below;
    }
    threads_run(jobs, sizeof *jobs, nt, cand_run);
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
    free(jobs);
    return n;
}

size_t vcache_candidates(const VCache *vc, const float *q, uint32_t dims, const uint32_t *pos, size_t m, size_t k,
                         uint32_t *out, size_t *n4, size_t *kept4) {
    VcQuery vq;
    *n4 = *kept4 = 0;
    if (k == 0 || k >= m || !prep_query(vc, q, dims, &vq)) return (size_t)-1;
    uint32_t *idx = xmalloc(sizeof(uint32_t) * (m + 1)), *mem;
    /* (a few thousand rows: the 4-bit pass cannot cut deep before its cut is set) */
    size_t n = cand_pass(&vq, in_slots(vc, pos, m, &mem), m, k, NULL, vq.q4 != NULL && m >= 8192, idx, n4, kept4);
    for (size_t i = 0; i < n; i++) out[i] = pos[idx[i]];
    free(idx);
    free(mem);
    vcache_query_free(&vq);
    return n;
}

size_t vcache_below(const VCache *vc, const float *q, uint32_t dims, const uint32_t *pos, size_t m, double below, uint32_t *out) {
    VcQuery vq;
    if (!prep_query(vc, q, dims, &vq)) return (size_t)-1;
    float cut = (float)below;
    if ((double)cut < below) cut = nextafterf(cut, INFINITY);
    size_t n4, kept4;
    uint32_t *mem;
    const uint32_t *slot = in_slots(vc, pos, m, &mem);
    size_t n = cand_pass(&vq, slot, m, 1, &cut, vq.q4 != NULL && m >= 1024, out, &n4, &kept4);
    for (size_t i = 0; i < n; i++) out[i] = pos[out[i]];
    free(mem);
    vcache_query_free(&vq);
    return n;
}
