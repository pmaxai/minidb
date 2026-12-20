/* Vector index method `ivf`: see ivf.h. */
#include "ivf.h"

#include "amx.h"
#include "vcache.h"

#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "distance.h"
#include "util.h"

typedef struct IvfEntry {
    int64_t rowid;
    Row *row;        /* the row seen at the last sync (rows are immutable; a
                        reference is held, so its address cannot come back
                        as another row) */
    uint32_t pos;    /* its position in t->rows then (= its index in ent) */
    uint32_t list;   /* UINT32_MAX: no usable vector */
    float r;         /* distance to its list's centroid */
} IvfEntry;

/* Members sorted by their distance to the centroid: a query at distance
 * D from the centroid can only be within K of members with r in
 * [D − K, D + K] (triangle inequality), found by binary search. */
/* A member's numbers for its int8 bound (vcache_row, without the codes). */
typedef struct CopyRow {
    float inv, err;
    int32_t csum;
    double norm2;
} CopyRow;

typedef struct IvfList {
    uint32_t *ent;   /* entry indices */
    float *r;        /* their distances to the centroid, ascending */
    uint32_t n, cap;
    double radius;   /* largest member distance to the centroid */
    /* the members' int8 codes (and numbers) from the column's copy, in
     * member order: a query's bound loop reads them in sequence instead
     * of one scattered row after another; cok false = stale (membership
     * or order changed), rebuilt when a query next reads the list */
    int8_t *cc;
    CopyRow *crow;
    uint32_t ccap;
    bool cok;
} IvfList;

struct Ivf {
    uint32_t dims;
    bool l2;
    int nlist;
    float *cent;     /* nlist × dims (unit length for cosine) */
    float *cnorm;    /* |c|² per centroid */
    /* search: the centroids in bf16 (rows of dpad, zero padded) and each
     * one's rounding error |c − bf16(c)| (rounded up); NULL without
     * AVX-512 BF16. Half the bytes of cent: the query's pass over all
     * centroids is bound by reading them (L3), and they now stay in L2 */
    uint16_t *cent16;
    float *cerr;
    uint32_t dpad;
    IvfList *lists;
    /* coarse groups of centroids, to place rows quickly: a row goes to the
     * nearest centroid of its PROBE nearest groups (any list is correct:
     * the radii cover whatever lands in a list) */
    int ncoarse;
    float *coarse;   /* ncoarse × dims */
    uint32_t *gstart; /* group g's centroids: gmem[gstart[g] .. gstart[g + 1]) */
    uint32_t *gmem;
    IvfEntry *ent;   /* by rowid */
    size_t nent;
    uint64_t version;
    size_t nrows;
    size_t nbad;     /* rows without a usable vector (NULL, zero, wrong size) */
};

#if defined(__x86_64__) || defined(__i386__)
#include <immintrin.h>
#define HAVE_X86 1
#endif

static float dot_scalar(const float *a, const float *b, uint32_t n) {
    float s[8] = {0};
    uint32_t i = 0;
    for (; i + 8 <= n; i += 8) {
        for (int j = 0; j < 8; j++) s[j] += a[i + j] * b[i + j];
    }
    float t = (s[0] + s[1]) + (s[2] + s[3]) + ((s[4] + s[5]) + (s[6] + s[7]));
    for (; i < n; i++) t += a[i] * b[i];
    return t;
}

#ifdef HAVE_X86
__attribute__((target("avx2,fma"))) static float dot_avx2(const float *a, const float *b, uint32_t n) {
    __m256 s0 = _mm256_setzero_ps(), s1 = s0, s2 = s0, s3 = s0;
    uint32_t i = 0;
    for (; i + 32 <= n; i += 32) {
        s0 = _mm256_fmadd_ps(_mm256_loadu_ps(a + i), _mm256_loadu_ps(b + i), s0);
        s1 = _mm256_fmadd_ps(_mm256_loadu_ps(a + i + 8), _mm256_loadu_ps(b + i + 8), s1);
        s2 = _mm256_fmadd_ps(_mm256_loadu_ps(a + i + 16), _mm256_loadu_ps(b + i + 16), s2);
        s3 = _mm256_fmadd_ps(_mm256_loadu_ps(a + i + 24), _mm256_loadu_ps(b + i + 24), s3);
    }
    for (; i + 8 <= n; i += 8) s0 = _mm256_fmadd_ps(_mm256_loadu_ps(a + i), _mm256_loadu_ps(b + i), s0);
    __m256 s = _mm256_add_ps(_mm256_add_ps(s0, s1), _mm256_add_ps(s2, s3));
    __m128 h = _mm_add_ps(_mm256_castps256_ps128(s), _mm256_extractf128_ps(s, 1));
    h = _mm_add_ps(h, _mm_movehl_ps(h, h));
    h = _mm_add_ss(h, _mm_shuffle_ps(h, h, 1));
    float r = _mm_cvtss_f32(h);
    for (; i < n; i++) r += a[i] * b[i];
    return r;
}
#endif

#ifdef HAVE_X86
__attribute__((target("avx2,fma"))) static inline float hsum8(__m256 s) {
    __m128 h = _mm_add_ps(_mm256_castps256_ps128(s), _mm256_extractf128_ps(s, 1));
    h = _mm_add_ps(h, _mm_movehl_ps(h, h));
    h = _mm_add_ss(h, _mm_shuffle_ps(h, h, 1));
    return _mm_cvtss_f32(h);
}

/* x·c0 … x·c3 with one load of x per chunk (n a multiple of 8). */
__attribute__((target("avx2,fma"))) static void dot4_avx2(const float *x, const float *const c[4], uint32_t n,
                                                         float out[4]) {
    __m256 s0 = _mm256_setzero_ps(), s1 = s0, s2 = s0, s3 = s0;
    for (uint32_t i = 0; i < n; i += 8) {
        __m256 v = _mm256_loadu_ps(x + i);
        s0 = _mm256_fmadd_ps(v, _mm256_loadu_ps(c[0] + i), s0);
        s1 = _mm256_fmadd_ps(v, _mm256_loadu_ps(c[1] + i), s1);
        s2 = _mm256_fmadd_ps(v, _mm256_loadu_ps(c[2] + i), s2);
        s3 = _mm256_fmadd_ps(v, _mm256_loadu_ps(c[3] + i), s3);
    }
    out[0] = hsum8(s0), out[1] = hsum8(s1), out[2] = hsum8(s2), out[3] = hsum8(s3);
}
#endif

static float (*dotf)(const float *, const float *, uint32_t) = NULL;
static bool use_dot4;

static void dot4(const float *x, const float *const c[4], uint32_t n, float out[4]) {
#ifdef HAVE_X86
    if (use_dot4 && n % 8 == 0) {
        dot4_avx2(x, c, n, out);
        return;
    }
#endif
    for (int i = 0; i < 4; i++) out[i] = dotf(x, c[i], n);
}

static void pick_dot(void) {
    if (dotf) return;
    dotf = dot_scalar;
#ifdef HAVE_X86
    if (__builtin_cpu_supports("avx2") && __builtin_cpu_supports("fma")) dotf = dot_avx2, use_dot4 = true;
#endif
}

/* The row's vector as the index sees it (unit length for cosine) in out;
 * false if it has none usable. */
static bool row_vec(const Row *r, int col, uint32_t dims, bool l2, float *out) {
    Value v = r->vals[col];
    if (v.type != VT_VECTOR || v.n != dims) return false;
    if (l2) {
        memcpy(out, v.u.v, sizeof(float) * dims);
        return true;
    }
    float ss = dotf(v.u.v, v.u.v, dims);
    if (!(ss > 0) || !isfinite(ss)) return false;
    float inv = (float)(1.0 / sqrt((double)ss));
    for (uint32_t i = 0; i < dims; i++) out[i] = v.u.v[i] * inv;
    return true;
}

/* Nearest centroid: max dot product for unit vectors, else min |c|² − 2x·c. */
static uint32_t nearest(const Ivf *ix, const float *x, const float *cnorm) {
    uint32_t best = 0;
    float bs = -INFINITY;
    for (int c = 0; c < ix->nlist; c++) {
        float d = dotf(x, ix->cent + (size_t)c * ix->dims, ix->dims);
        float s = ix->l2 ? 2 * d - cnorm[c] : d;
        if (s > bs) bs = s, best = (uint32_t)c;
    }
    return best;
}

enum { PROBE = 3 };

/* The nearest centroid among those of x's PROBE nearest coarse groups. */
static uint32_t nearest_fast(const Ivf *ix, const float *x, const float *cnorm, const float *gnorm) {
    if (!ix->coarse) return nearest(ix, x, cnorm);
    int top[PROBE];
    float ts[PROBE];
    int nt = 0;
    for (int g = 0; g < ix->ncoarse; g++) {
        float d = dotf(x, ix->coarse + (size_t)g * ix->dims, ix->dims);
        float s = ix->l2 ? 2 * d - gnorm[g] : d;
        if (nt < PROBE) {
            top[nt] = g, ts[nt++] = s;
        } else {
            int w = 0;
            for (int i = 1; i < PROBE; i++) {
                if (ts[i] < ts[w]) w = i;
            }
            if (s > ts[w]) top[w] = g, ts[w] = s;
        }
    }
    uint32_t best = 0;
    float bs = -INFINITY;
    for (int i = 0; i < nt; i++) {
        uint32_t m = ix->gstart[top[i]], end = ix->gstart[top[i] + 1];
        for (; m + 4 <= end; m += 4) {
            const float *c4[4];
            float d4[4];
            for (int j = 0; j < 4; j++) c4[j] = ix->cent + (size_t)ix->gmem[m + j] * ix->dims;
            dot4(x, c4, ix->dims, d4);
            for (int j = 0; j < 4; j++) {
                uint32_t c = ix->gmem[m + j];
                float s = ix->l2 ? 2 * d4[j] - cnorm[c] : d4[j];
                if (s > bs) bs = s, best = c;
            }
        }
        for (; m < end; m++) {
            uint32_t c = ix->gmem[m];
            float d = dotf(x, ix->cent + (size_t)c * ix->dims, ix->dims);
            float s = ix->l2 ? 2 * d - cnorm[c] : d;
            if (s > bs) bs = s, best = c;
        }
    }
    return best;
}


/* With AMX: the nearest centroids of n vectors (x, n × dims) from all
 * the centroids at once, 64 vectors per product on bf16 tiles (scores
 * x·c, minus |c|²/2 for L2: the bias). Rounding may pick a centroid a
 * little farther than the nearest; any list is correct (its radius
 * covers what lands in it), only pruning gets a little weaker. */
enum { AMX_ROWS = 64 };

/* The nearest centroid of each of the n vectors x (unit length for
 * cosine): the largest x·c − |c|²/2 (bias; none for cosine) on tiles. */
static void nearest_amx(const AmxMat *C, const float *bias, const float *x, size_t n, uint32_t dims, uint32_t *lab) {
    for (size_t i = 0; i < n; i += AMX_ROWS) {
        int T = n - i < AMX_ROWS ? (int)(n - i) : AMX_ROWS;
        uint16_t *Xb = amx_act(C, x + i * dims, T);
        amx_argmax(C, Xb, T, bias, lab + i);
        free(Xb);
    }
}

typedef struct LabelJob {
    const AmxMat *C;
    const float *bias, *x;
    size_t n;
    uint32_t dims;
    uint32_t *lab;
} LabelJob;

static void *label_run(void *arg) {
    LabelJob *j = arg;
    nearest_amx(j->C, j->bias, j->x, j->n, j->dims, j->lab);
    return NULL;
}

static int ncpu(void);

/* nearest_amx over n vectors on up to ncpu threads. */
static void labels_amx(const AmxMat *C, const float *bias, const float *x, size_t n, uint32_t dims, uint32_t *lab) {
    int nt = ncpu();
    if ((size_t)nt > n / 1024) nt = (int)(n / 1024);
    if (nt < 1) nt = 1;
    LabelJob jobs[8];
    pthread_t tid[8];
    bool started[8] = {false};
    for (int k = 0; k < nt; k++) {
        size_t lo = n * (size_t)k / (size_t)nt, hi = n * (size_t)(k + 1) / (size_t)nt;
        jobs[k] = (LabelJob){C, bias, x + lo * dims, hi - lo, dims, lab + lo};
    }
    for (int k = 1; k < nt; k++) started[k] = pthread_create(&tid[k], NULL, label_run, &jobs[k]) == 0;
    label_run(&jobs[0]);
    for (int k = 1; k < nt; k++) {
        if (started[k]) pthread_join(tid[k], NULL);
        else label_run(&jobs[k]);
    }
}

/* The centroids as tiles (NULL without AMX) and, for L2, −|c|²/2. */
static AmxMat *cent_tiles(const Ivf *ix, const float *cnorm, float **bias) {
    *bias = NULL;
    if (!amx_has_tiles() || getenv("MINIDB_IVF_NO_AMX")) return NULL; /* (the dot-product kernel is slower than coarse groups here) */
    AmxMat *C = amx_pack(ix->cent, ix->nlist, (int)ix->dims);
    if (C && ix->l2) {
        *bias = xmalloc(sizeof(float) * (size_t)(ix->nlist + 1));
        for (int c = 0; c < ix->nlist; c++) (*bias)[c] = -0.5f * cnorm[c];
    }
    return C;
}

static void cent_norms(const Ivf *ix, float *cnorm) {
    for (int c = 0; c < ix->nlist; c++) {
        const float *p = ix->cent + (size_t)c * ix->dims;
        cnorm[c] = dotf(p, p, ix->dims);
    }
}

/* x (n floats) as bf16 (round to nearest even) in out, zero padded to
 * pad; *err = |x − bf16(x)| and *norm = |bf16(x)|, both rounded up. */
static uint16_t bf16_of(float f) {
    uint32_t u;
    memcpy(&u, &f, sizeof u);
    u += 0x7fffu + ((u >> 16) & 1u);
    return (uint16_t)(u >> 16);
}

static float bf16_val(uint16_t h) {
    uint32_t u = (uint32_t)h << 16;
    float f;
    memcpy(&f, &u, sizeof f);
    return f;
}

static void bf16_row(const float *x, uint32_t n, uint32_t pad, uint16_t *out, double *err, double *norm) {
    double e = 0, nn = 0;
    for (uint32_t i = 0; i < pad; i++) {
        out[i] = i < n ? bf16_of(x[i]) : 0;
        double v = bf16_val(out[i]), d = i < n ? (double)x[i] - v : 0;
        e += d * d;
        nn += v * v;
    }
    *err = sqrt(e) * (1 + 1e-9) + 1e-30;
    *norm = sqrt(nn) * (1 + 1e-9);
}

#ifdef HAVE_X86
#define BF16_FN __attribute__((target("avx512f,avx512bf16")))
/* out[c] = q·C[c] for n rows of C (pad bf16 each, a multiple of 32),
 * four rows at a time for independent sums. */
BF16_FN static void dots_bf16_x86(const uint16_t *q, const uint16_t *C, uint32_t pad, int n, float *out) {
    int c = 0;
    for (; c + 4 <= n; c += 4) {
        const uint16_t *p = C + (size_t)c * pad;
        __m512 a0 = _mm512_setzero_ps(), a1 = a0, a2 = a0, a3 = a0;
        for (uint32_t i = 0; i < pad; i += 32) {
            __m512bh x = (__m512bh)_mm512_loadu_si512(q + i);
            a0 = _mm512_dpbf16_ps(a0, x, (__m512bh)_mm512_loadu_si512(p + i));
            a1 = _mm512_dpbf16_ps(a1, x, (__m512bh)_mm512_loadu_si512(p + pad + i));
            a2 = _mm512_dpbf16_ps(a2, x, (__m512bh)_mm512_loadu_si512(p + 2 * pad + i));
            a3 = _mm512_dpbf16_ps(a3, x, (__m512bh)_mm512_loadu_si512(p + 3 * pad + i));
        }
        out[c] = _mm512_reduce_add_ps(a0);
        out[c + 1] = _mm512_reduce_add_ps(a1);
        out[c + 2] = _mm512_reduce_add_ps(a2);
        out[c + 3] = _mm512_reduce_add_ps(a3);
    }
    for (; c < n; c++) {
        const uint16_t *p = C + (size_t)c * pad;
        __m512 a0 = _mm512_setzero_ps();
        for (uint32_t i = 0; i < pad; i += 32) {
            a0 = _mm512_dpbf16_ps(a0, (__m512bh)_mm512_loadu_si512(q + i), (__m512bh)_mm512_loadu_si512(p + i));
        }
        out[c] = _mm512_reduce_add_ps(a0);
    }
}
#endif

static void dots_bf16(const uint16_t *q, const uint16_t *C, uint32_t pad, int n, float *out) {
#ifdef HAVE_X86
    dots_bf16_x86(q, C, pad, n, out);
#else
    (void)q, (void)C, (void)pad, (void)n, (void)out;
#endif
}

/* The bf16 centroids for search (only with AVX-512 BF16; up to 2^-9
 * relative rounding per element, covered by cerr in the bounds).
 * MINIDB_IVF_F32_CENTROIDS=1 keeps the f32 pass (for measurements). */
static void cent_bf16(Ivf *ix) {
#ifdef HAVE_X86
    if (!__builtin_cpu_supports("avx512bf16") || getenv("MINIDB_IVF_F32_CENTROIDS")) return;
    ix->dpad = (ix->dims + 31) / 32 * 32;
    ix->cent16 = xmalloc(sizeof(uint16_t) * (size_t)ix->nlist * ix->dpad);
    ix->cerr = xmalloc(sizeof(float) * (size_t)(ix->nlist + 1));
    for (int c = 0; c < ix->nlist; c++) {
        double e, nn;
        bf16_row(ix->cent + (size_t)c * ix->dims, ix->dims, ix->dpad, ix->cent16 + (size_t)c * ix->dpad, &e, &nn);
        ix->cerr[c] = nextafterf((float)e, INFINITY);
    }
#else
    (void)ix;
#endif
}

/* ---- assigning many rows on all cores ---- */

typedef struct AssignJob {
    const Ivf *ix;
    const Table *t;
    int col;
    const float *cnorm, *gnorm;
    const AmxMat *C;      /* centroids as tiles (AMX), else NULL */
    const float *bias;
    IvfEntry *ent;
    const uint32_t *todo; /* entry indices to place */
    size_t lo, hi;
    double *dist;         /* per todo item: distance to its centroid */
} AssignJob;

/* AMX: blocks of AMX_ROWS entries, their vectors gathered first. */
static void assign_block_amx(AssignJob *j) {
    uint32_t dims = j->ix->dims;
    float *xs = xmalloc(sizeof(float) * AMX_ROWS * dims + 1);
    size_t at[AMX_ROWS];
    uint32_t lab[AMX_ROWS];
    for (size_t i = j->lo; i < j->hi;) {
        int g = 0;
        for (; i < j->hi && g < AMX_ROWS; i++) {
            if (i + 2 < j->hi) { /* the vector two rows ahead (rows are spread over memory) */
                const Value *pv = &j->ent[j->todo[i + 2]].row->vals[j->col];
                if (pv->type == VT_VECTOR) {
                    const char *pc = (const char *)pv->u.v;
                    for (uint32_t o = 0; o < dims * 4; o += 64) __builtin_prefetch(pc + o);
                }
            }
            IvfEntry *e = &j->ent[j->todo[i]];
            if (!row_vec(e->row, j->col, dims, j->ix->l2, xs + (size_t)g * dims)) {
                e->list = UINT32_MAX;
                continue;
            }
            at[g++] = i;
        }
        nearest_amx(j->C, j->bias, xs, (size_t)g, dims, lab);
        for (int k = 0; k < g; k++) {
            const float *x = xs + (size_t)k * dims, *c = j->ix->cent + (size_t)lab[k] * dims;
            IvfEntry *e = &j->ent[j->todo[at[k]]];
            e->list = lab[k];
            double d2 = (double)dotf(x, x, dims) + j->cnorm[lab[k]] - 2.0 * dotf(x, c, dims);
            j->dist[at[k]] = sqrt(d2 > 0 ? d2 : 0);
            e->r = (float)j->dist[at[k]];
        }
    }
    free(xs);
}

static void *assign_run(void *arg) {
    AssignJob *j = arg;
    if (j->C) {
        assign_block_amx(j);
        return NULL;
    }
    float *x = xmalloc(sizeof(float) * (j->ix->dims + 1));
    for (size_t i = j->lo; i < j->hi; i++) {
        IvfEntry *e = &j->ent[j->todo[i]];
        if (!row_vec(e->row, j->col, j->ix->dims, j->ix->l2, x)) {
            e->list = UINT32_MAX;
            continue;
        }
        e->list = nearest_fast(j->ix, x, j->cnorm, j->gnorm);
        const float *c = j->ix->cent + (size_t)e->list * j->ix->dims;
        /* |x − c|² = |x|² + |c|² − 2 x·c */
        double d2 = (double)dotf(x, x, j->ix->dims) + j->cnorm[e->list] - 2.0 * dotf(x, c, j->ix->dims);
        j->dist[i] = sqrt(d2 > 0 ? d2 : 0);
        e->r = (float)j->dist[i];
    }
    free(x);
    return NULL;
}

static int ncpu(void) {
    long c = sysconf(_SC_NPROCESSORS_ONLN);
    return c < 1 ? 1 : c > 8 ? 8 : (int)c;
}

/* Places the entries todo[0..n) in their nearest lists' numbers (e->list)
 * and widens the radii. */
static void assign(Ivf *ix, const Table *t, int col, const uint32_t *todo, size_t n) {
    if (!n) return;
    float *cnorm = xmalloc(sizeof(float) * (size_t)(ix->nlist + 1));
    cent_norms(ix, cnorm);
    float *gnorm = xmalloc(sizeof(float) * (size_t)(ix->ncoarse + 1));
    for (int g = 0; g < ix->ncoarse; g++) {
        const float *p = ix->coarse + (size_t)g * ix->dims;
        gnorm[g] = dotf(p, p, ix->dims);
    }
    double *dist = xmalloc(sizeof(double) * (n + 1));
    float *bias;
    AmxMat *C = cent_tiles(ix, cnorm, &bias);
    int nt = ncpu();
    if ((size_t)nt > n / 2048) nt = (int)(n / 2048);
    if (nt < 1) nt = 1;
    AssignJob jobs[8];
    pthread_t tid[8];
    bool started[8] = {false};
    for (int k = 0; k < nt; k++) {
        jobs[k] = (AssignJob){ix, t, col, cnorm, gnorm, C, bias, ix->ent, todo, n * (size_t)k / (size_t)nt,
                              n * (size_t)(k + 1) / (size_t)nt, dist};
    }
    for (int k = 1; k < nt; k++) started[k] = pthread_create(&tid[k], NULL, assign_run, &jobs[k]) == 0;
    assign_run(&jobs[0]);
    for (int k = 1; k < nt; k++) {
        if (started[k]) pthread_join(tid[k], NULL);
        else assign_run(&jobs[k]);
    }
    for (size_t i = 0; i < n; i++) {
        const IvfEntry *e = &ix->ent[todo[i]];
        if (e->list != UINT32_MAX && dist[i] > ix->lists[e->list].radius) ix->lists[e->list].radius = dist[i];
    }
    free(dist);
    amx_free(C);
    free(bias);
    free(gnorm);
    free(cnorm);
}

/* Groups the centroids under about √nlist coarse centroids (k-means on
 * the centroids themselves). */
static void free_coarse(Ivf *ix) {
    free(ix->coarse);
    free(ix->gstart);
    free(ix->gmem);
    ix->coarse = NULL;
    ix->gstart = ix->gmem = NULL;
    ix->ncoarse = 0;
}

static void build_coarse(Ivf *ix) {
    free_coarse(ix);
    int nl = ix->nlist, ng = (int)sqrt((double)nl);
    if (ng < 4 || ng * PROBE >= nl) return; /* few lists: place exactly */
    uint32_t dims = ix->dims;
    ix->ncoarse = ng;
    ix->coarse = xmalloc(sizeof(float) * (size_t)ng * dims);
    for (int g = 0; g < ng; g++) {
        memcpy(ix->coarse + (size_t)g * dims, ix->cent + (size_t)(g * nl / ng) * dims, sizeof(float) * dims);
    }
    uint32_t *lab = xmalloc(sizeof(uint32_t) * (size_t)(nl + 1));
    double *acc = xmalloc(sizeof(double) * (size_t)ng * dims);
    size_t *cnt = xmalloc(sizeof(size_t) * (size_t)(ng + 1));
    float *gn = xmalloc(sizeof(float) * (size_t)(ng + 1));
    for (int round = 0; round < 4; round++) {
        for (int g = 0; g < ng; g++) {
            const float *p = ix->coarse + (size_t)g * dims;
            gn[g] = dotf(p, p, dims);
        }
        for (int c = 0; c < nl; c++) {
            const float *x = ix->cent + (size_t)c * dims;
            float bs = INFINITY;
            for (int g = 0; g < ng; g++) {
                float d = gn[g] - 2 * dotf(x, ix->coarse + (size_t)g * dims, dims); /* |x − g|² − |x|² */
                if (d < bs) bs = d, lab[c] = (uint32_t)g;
            }
        }
        memset(acc, 0, sizeof(double) * (size_t)ng * dims);
        memset(cnt, 0, sizeof(size_t) * (size_t)ng);
        for (int c = 0; c < nl; c++) {
            for (uint32_t d = 0; d < dims; d++) acc[(size_t)lab[c] * dims + d] += ix->cent[(size_t)c * dims + d];
            cnt[lab[c]]++;
        }
        for (int g = 0; g < ng; g++) {
            if (!cnt[g]) continue;
            for (uint32_t d = 0; d < dims; d++) ix->coarse[(size_t)g * dims + d] = (float)(acc[(size_t)g * dims + d] / (double)cnt[g]);
        }
    }
    free(gn);
    ix->gstart = xcalloc((size_t)ng + 2, sizeof(uint32_t));
    ix->gmem = xmalloc(sizeof(uint32_t) * (size_t)(nl + 1));
    for (int c = 0; c < nl; c++) ix->gstart[lab[c] + 1]++;
    for (int g = 0; g < ng; g++) ix->gstart[g + 1] += ix->gstart[g];
    uint32_t *fill = xmalloc(sizeof(uint32_t) * (size_t)(ng + 1));
    memcpy(fill, ix->gstart, sizeof(uint32_t) * (size_t)ng);
    for (int c = 0; c < nl; c++) ix->gmem[fill[lab[c]]++] = (uint32_t)c;
    free(fill);
    free(cnt);
    free(acc);
    free(lab);
}

typedef struct RSort {
    float r;
    uint32_t e;
} RSort;

static int by_r(const void *a, const void *b) {
    const RSort *x = a, *y = b;
    return (x->r > y->r) - (x->r < y->r);
}

/* Lists rebuilt from the entries' list numbers, members by distance. */
static void fill_lists(Ivf *ix) {
    for (int c = 0; c < ix->nlist; c++) ix->lists[c].n = 0, ix->lists[c].cok = false;
    ix->nbad = 0;
    for (size_t i = 0; i < ix->nent; i++) {
        uint32_t l = ix->ent[i].list;
        if (l == UINT32_MAX) {
            ix->nbad++;
            continue;
        }
        IvfList *L = &ix->lists[l];
        if (L->n == L->cap) {
            L->cap = L->cap ? L->cap * 2 : 16;
            L->ent = xrealloc(L->ent, sizeof(uint32_t) * L->cap);
            L->r = xrealloc(L->r, sizeof(float) * L->cap);
        }
        L->ent[L->n++] = (uint32_t)i;
    }
    RSort *tmp = NULL;
    size_t tcap = 0;
    for (int c = 0; c < ix->nlist; c++) {
        IvfList *L = &ix->lists[c];
        if (L->n > tcap) {
            tcap = L->n;
            tmp = xrealloc(tmp, sizeof(RSort) * tcap);
        }
        for (uint32_t m = 0; m < L->n; m++) tmp[m] = (RSort){ix->ent[L->ent[m]].r, L->ent[m]};
        qsort(tmp, L->n, sizeof(RSort), by_r);
        for (uint32_t m = 0; m < L->n; m++) L->ent[m] = tmp[m].e, L->r[m] = tmp[m].r;
    }
    free(tmp);
}

/* L's members' int8 codes and numbers in member order, from the
 * column's copy vc (up to date for the table: codes depend only on the
 * row's vector). */
static void list_copy(IvfList *L, const VCache *vc, uint32_t d) {
    if (L->n > L->ccap) {
        L->ccap = L->n + L->n / 4 + 8;
        free(L->cc);
        L->cc = xmalloc((size_t)L->ccap * d);
        L->crow = xrealloc(L->crow, sizeof(CopyRow) * L->ccap);
    }
    for (uint32_t m = 0; m < L->n; m++) {
        if (m + 8 < L->n) vcache_prefetch(vc, L->ent[m + 8]);
        VcRow r;
        vcache_row(vc, L->ent[m], &r);
        memcpy(L->cc + (size_t)m * d, r.codes, d);
        L->crow[m] = (CopyRow){r.inv, r.err, r.csum, r.norm2};
    }
    L->cok = true;
}

typedef struct CopyJob {
    Ivf *ix;
    const VCache *vc;
    int from, to;
} CopyJob;

static void *copy_run(void *arg) {
    CopyJob *j = arg;
    for (int c = j->from; c < j->to; c++) list_copy(&j->ix->lists[c], j->vc, j->ix->dims);
    return NULL;
}

/* Every list's code copy, on all cores (a scattered gather: memory
 * latency, so the cores add up). */
static void copy_lists(Ivf *ix, const VCache *vc) {
    int nt = ncpu();
    if (nt > 8) nt = 8;
    if ((size_t)nt > ix->nent / 4096) nt = (int)(ix->nent / 4096);
    if (nt < 1) nt = 1;
    CopyJob jobs[8];
    pthread_t tid[8];
    bool started[8] = {false};
    /* shares of about equal member counts */
    size_t total = 0, acc = 0;
    for (int c = 0; c < ix->nlist; c++) total += ix->lists[c].n;
    int c = 0;
    for (int k = 0; k < nt; k++) {
        jobs[k] = (CopyJob){ix, vc, c, c};
        size_t goal = total * (size_t)(k + 1) / (size_t)nt;
        while (c < ix->nlist && (acc < goal || k == nt - 1)) acc += ix->lists[c++].n;
        jobs[k].to = c;
    }
    for (int k = 1; k < nt; k++) started[k] = pthread_create(&tid[k], NULL, copy_run, &jobs[k]) == 0;
    copy_run(&jobs[0]);
    for (int k = 1; k < nt; k++) {
        if (started[k]) pthread_join(tid[k], NULL);
        else copy_run(&jobs[k]);
    }
}

/* ---- build ---- */

static uint64_t mix(uint64_t x) {
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdULL;
    x ^= x >> 33;
    return x;
}

/* a[d] += x[d] in doubles (the same sums as the plain loop, which gcc
 * -O2 leaves scalar: the Lloyd rounds' centroid sums). */
#ifdef HAVE_X86
__attribute__((target("avx2"))) static void add_f64_avx2(double *a, const float *x, uint32_t n) {
    uint32_t d = 0;
    for (; d + 8 <= n; d += 8) {
        __m256 v = _mm256_loadu_ps(x + d);
        _mm256_storeu_pd(a + d, _mm256_add_pd(_mm256_loadu_pd(a + d), _mm256_cvtps_pd(_mm256_castps256_ps128(v))));
        _mm256_storeu_pd(a + d + 4,
                         _mm256_add_pd(_mm256_loadu_pd(a + d + 4), _mm256_cvtps_pd(_mm256_extractf128_ps(v, 1))));
    }
    for (; d < n; d++) a[d] += x[d];
}
#endif

static void add_f64(double *a, const float *x, uint32_t n) {
#ifdef HAVE_X86
    if (__builtin_cpu_supports("avx2")) {
        add_f64_avx2(a, x, n);
        return;
    }
#endif
    for (uint32_t d = 0; d < n; d++) a[d] += x[d];
}

Ivf *ivf_build(const Table *t, int col, bool l2, int nlist) {
    pick_dot();
    uint32_t dims = (uint32_t)t->cols[col].vec_dims;
    size_t n = t->rows.len;
    if (dims == 0 || n == 0 || n > UINT32_MAX) return NULL;
    Ivf *ix = xcalloc(1, sizeof *ix);
    ix->dims = dims;
    ix->l2 = l2;
    if (nlist <= 0) nlist = (int)(2 * sqrt((double)n));
    if (nlist < 1) nlist = 1;
    if (nlist > 4096) nlist = 4096;
    if ((size_t)nlist > n) nlist = (int)n;
    ix->nlist = nlist;
    /* the sample: up to 16 rows per list, spread over the table */
    size_t ns = (size_t)nlist * 16;
    if (ns > n) ns = n;
    float *sample = xmalloc(sizeof(float) * ns * dims + 1);
    size_t got = 0;
    for (size_t i = 0; i < ns; i++) {
        size_t r = (size_t)((double)i * (double)n / (double)ns);
        if (row_vec(t->rows.items[r], col, dims, l2, sample + got * dims)) got++;
    }
    if (got == 0) {
        free(sample);
        free(ix);
        return NULL;
    }
    if ((size_t)nlist > got) ix->nlist = nlist = (int)got;
    ix->cent = xmalloc(sizeof(float) * (size_t)nlist * dims);
    for (int c = 0; c < nlist; c++) {
        size_t s = (size_t)((double)c * (double)got / (double)nlist);
        memcpy(ix->cent + (size_t)c * dims, sample + s * dims, sizeof(float) * dims);
    }
    /* Lloyd rounds on the sample (spherical for cosine) */
    uint32_t *lab = xmalloc(sizeof(uint32_t) * (got + 1));
    double *acc = xmalloc(sizeof(double) * (size_t)nlist * dims);
    size_t *cnt = xmalloc(sizeof(size_t) * (size_t)(nlist + 1));
    float *cnorm = xmalloc(sizeof(float) * (size_t)(nlist + 1));
    float *gnorm = xmalloc(sizeof(float) * (size_t)(nlist + 1));
    bool tiles = amx_has_tiles() && !getenv("MINIDB_IVF_NO_AMX");
    for (int round = 0; round < 5; round++) {
        cent_norms(ix, cnorm);
        if (tiles) { /* every centroid at once on tiles, on all cores */
            float *bias;
            AmxMat *C = cent_tiles(ix, cnorm, &bias);
            labels_amx(C, bias, sample, got, dims, lab);
            amx_free(C);
            free(bias);
        } else {
            build_coarse(ix); /* (the same quick placement as for rows) */
            for (int g = 0; g < ix->ncoarse; g++) {
                const float *p = ix->coarse + (size_t)g * dims;
                gnorm[g] = dotf(p, p, dims);
            }
            for (size_t i = 0; i < got; i++) lab[i] = nearest_fast(ix, sample + i * dims, cnorm, gnorm);
        }
        memset(acc, 0, sizeof(double) * (size_t)nlist * dims);
        memset(cnt, 0, sizeof(size_t) * (size_t)nlist);
        for (size_t i = 0; i < got; i++) {
            double *a = acc + (size_t)lab[i] * dims;
            const float *x = sample + i * dims;
            add_f64(a, x, dims);
            cnt[lab[i]]++;
        }
        for (int c = 0; c < nlist; c++) {
            float *p = ix->cent + (size_t)c * dims;
            if (!cnt[c]) { /* empty: reseed from a sample row */
                memcpy(p, sample + (mix((uint64_t)c * 7919 + (uint64_t)round) % got) * dims, sizeof(float) * dims);
                continue;
            }
            double ss = 0;
            for (uint32_t d = 0; d < dims; d++) {
                double m = acc[(size_t)c * dims + d] / (double)cnt[c];
                p[d] = (float)m;
                ss += m * m;
            }
            if (!l2 && ss > 0) {
                float inv = (float)(1.0 / sqrt(ss));
                for (uint32_t d = 0; d < dims; d++) p[d] *= inv;
            }
        }
    }
    free(gnorm);
    free(cnorm);
    free(cnt);
    free(acc);
    free(lab);
    free(sample);
    if (!tiles) build_coarse(ix); /* (tiles place rows against every centroid) */
    ix->cnorm = xmalloc(sizeof(float) * (size_t)(nlist + 1));
    cent_norms(ix, ix->cnorm);
    cent_bf16(ix);
    ix->lists = xcalloc((size_t)nlist, sizeof(IvfList));
    ix->ent = xmalloc(sizeof(IvfEntry) * (n + 1));
    ix->nent = n;
    uint32_t *todo = xmalloc(sizeof(uint32_t) * (n + 1));
    for (size_t i = 0; i < n; i++) {
        Row *r = t->rows.items[i];
        r->refs++;
        ix->ent[i] = (IvfEntry){r->rowid, r, (uint32_t)i, UINT32_MAX, 0};
        todo[i] = (uint32_t)i;
    }
    assign(ix, t, col, todo, n);
    free(todo);
    fill_lists(ix);
    /* the lists' code copies now (a scattered pass over the int8 copy, as
     * the first query of every list would make) */
    VCache *vc = vcache_peek((Table *)t, col, l2);
    if (vc) copy_lists(ix, vc);
    ix->version = t->version;
    ix->nrows = n;
    return ix;
}

void ivf_free(Ivf *ix) {
    if (!ix) return;
    for (int c = 0; c < ix->nlist; c++) {
        free(ix->lists[c].ent);
        free(ix->lists[c].r);
        free(ix->lists[c].cc);
        free(ix->lists[c].crow);
    }
    free(ix->lists);
    free(ix->cent);
    free(ix->cnorm);
    free(ix->cent16);
    free(ix->cerr);
    free_coarse(ix);
    for (size_t e = 0; e < ix->nent; e++) row_unref(ix->ent[e].row);
    free(ix->ent);
    free(ix);
}

/* ---- upkeep ---- */

/* Member e (with distance r) into list L, keeping it sorted by r. */
static void list_insert(IvfList *L, uint32_t e, float r) {
    L->cok = false;
    if (L->n == L->cap) {
        L->cap = L->cap ? L->cap * 2 : 16;
        L->ent = xrealloc(L->ent, sizeof(uint32_t) * L->cap);
        L->r = xrealloc(L->r, sizeof(float) * L->cap);
    }
    uint32_t lo = 0, hi = L->n;
    while (lo < hi) {
        uint32_t mid = (lo + hi) / 2;
        if (L->r[mid] <= r) lo = mid + 1;
        else hi = mid;
    }
    memmove(L->ent + lo + 1, L->ent + lo, sizeof(uint32_t) * (L->n - lo));
    memmove(L->r + lo + 1, L->r + lo, sizeof(float) * (L->n - lo));
    L->ent[lo] = e;
    L->r[lo] = r;
    L->n++;
}

void ivf_sync(Ivf *ix, const Table *t, int col) {
    if (ix->version == t->version && ix->nrows == t->rows.len) return;
    size_t n = t->rows.len;
    bool ordered = true;
    for (size_t i = 1; i < n && ordered; i++) ordered = t->rows.items[i - 1]->rowid < t->rows.items[i]->rowid;
    IvfEntry *ne = xmalloc(sizeof(IvfEntry) * (n + 1));
    uint32_t *todo = xmalloc(sizeof(uint32_t) * (n + 1));
    /* old entry → its new index (UINT32_MAX: gone or changed) */
    uint32_t *map = xmalloc(sizeof(uint32_t) * (ix->nent + 1));
    for (size_t e = 0; e < ix->nent; e++) map[e] = UINT32_MAX;
    size_t ntodo = 0, j = 0;
    for (size_t i = 0; i < n; i++) {
        Row *r = t->rows.items[i];
        ne[i] = (IvfEntry){r->rowid, r, (uint32_t)i, UINT32_MAX, 0};
        if (ordered) {
            while (j < ix->nent && ix->ent[j].rowid < r->rowid) j++;
            if (j < ix->nent && ix->ent[j].rowid == r->rowid && ix->ent[j].row == r &&
                ix->ent[j].list != UINT32_MAX) {
                ne[i].list = ix->ent[j].list; /* unchanged row: stays (its reference too) */
                ne[i].r = ix->ent[j].r;
                map[j] = (uint32_t)i;
                continue;
            }
        }
        r->refs++;
        todo[ntodo++] = (uint32_t)i;
    }
    /* the lists keep their order: members renumbered, the gone dropped */
    for (int c = 0; c < ix->nlist; c++) {
        IvfList *L = &ix->lists[c];
        uint32_t o = 0;
        for (uint32_t m = 0; m < L->n; m++) {
            uint32_t e = map[L->ent[m]];
            if (e == UINT32_MAX) continue;
            L->ent[o] = e;
            L->r[o++] = L->r[m];
        }
        if (o != L->n) L->cok = false;
        L->n = o;
    }
    for (size_t e = 0; e < ix->nent; e++) {
        if (map[e] == UINT32_MAX) row_unref(ix->ent[e].row);
    }
    free(map);
    free(ix->ent);
    ix->ent = ne;
    ix->nent = n;
    assign(ix, t, col, todo, ntodo);
    ix->nbad = 0;
    for (size_t i = 0; i < ntodo; i++) {
        const IvfEntry *e = &ix->ent[todo[i]];
        if (e->list == UINT32_MAX) ix->nbad++;
        else list_insert(&ix->lists[e->list], todo[i], e->r);
    }
    free(todo);
    ix->version = t->version;
    ix->nrows = n;
}

/* ---- search ---- */

typedef struct Order {
    double lb;   /* lower bound of the list's distances, in the metric */
    double dlo, dhi; /* the L2 distance of the query to the centroid is in [dlo, dhi] */
    int list;
} Order;

/* ord[] as a min-heap on lb: lists are taken nearest bound first and
 * usually only a few are, so heapifying (O(n)) and popping beats sorting
 * all ~900 (qsort with a comparator call: ~80 µs, a quarter of a query). */
static void ord_down(Order *h, int n, int i) {
    Order x = h[i];
    for (;;) {
        int l = 2 * i + 1;
        if (l >= n) break;
        if (l + 1 < n && h[l + 1].lb < h[l].lb) l++;
        if (!(h[l].lb < x.lb)) break;
        h[i] = h[l];
        i = l;
    }
    h[i] = x;
}

static void ord_heapify(Order *h, int n) {
    for (int i = n / 2; i-- > 0;) ord_down(h, n, i);
}

static Order ord_pop(Order *h, int *n) {
    Order top = h[0];
    h[0] = h[--*n];
    if (*n > 1) ord_down(h, *n, 0);
    return top;
}

static void heap_down(double *h, size_t n, size_t i) {
    for (;;) {
        size_t l = 2 * i + 1, m = i;
        if (l < n && h[l] > h[m]) m = l;
        if (l + 1 < n && h[l + 1] > h[m]) m = l + 1;
        if (m == i) return;
        double tmp = h[i];
        h[i] = h[m];
        h[m] = tmp;
        i = m;
    }
}

/* Members ahead whose int8 bound data is prefetched (scattered rows:
 * every line of the codes is a miss). */
#ifndef IVF_PF
#define IVF_PF 8
#endif
/* Rows that passed their bound, read together (their misses overlap). */
#ifndef IVF_BATCH
#define IVF_BATCH 4
#endif

typedef struct Cand {
    double d;
    uint32_t pos;
} Cand;

static int by_pos(const void *a, const void *b) {
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return (x > y) - (x < y);
}

/* Members of the lists ord[0..n) (any order) that the k-th distance kth
 * does not exclude (list bound and annulus). */
static size_t annulus_rows(const Ivf *ix, const Order *ord, int n, double kth) {
    double kl2 = (ix->l2 ? kth : sqrt(2 * kth)) * (1 + 1e-6) + 1e-4;
    size_t total = 0;
    for (int i = 0; i < n; i++) {
        if (ord[i].lb > kth + 1e-6 + 1e-6 * kth) continue;
        const IvfList *L = &ix->lists[ord[i].list];
        double lo = ord[i].dlo - kl2, hi = ord[i].dhi + kl2;
        uint32_t a0 = 0, b0 = L->n;
        while (a0 < b0) {
            uint32_t mid = (a0 + b0) / 2;
            if (L->r[mid] < lo) a0 = mid + 1;
            else b0 = mid;
        }
        uint32_t a1 = a0, b1 = L->n;
        while (a1 < b1) {
            uint32_t mid = (a1 + b1) / 2;
            if (L->r[mid] <= hi) a1 = mid + 1;
            else b1 = mid;
        }
        total += a1 - a0;
    }
    return total;
}

/* The k smallest distances so far (a max-heap: h[0] is the k-th once hn
 * == k) and every row that was not farther than h[0] when tested. */
typedef struct Top {
    double *h;
    size_t hn, k;
    Cand *cand;
    size_t nc, cap;
    Arena *a;
} Top;

static void top_add(Top *t, double d, uint32_t pos) {
    if (t->hn < t->k) {
        t->h[t->hn++] = d;
        if (t->hn == t->k) {
            for (size_t i = t->k / 2; i-- > 0;) heap_down(t->h, t->k, i);
        }
    } else if (d < t->h[0]) {
        t->h[0] = d;
        heap_down(t->h, t->k, 0);
    } else if (d > t->h[0]) {
        return;
    }
    if (t->nc == t->cap) {
        t->cand = arena_realloc(t->a, t->cand, sizeof(Cand) * t->cap, sizeof(Cand) * t->cap * 2);
        t->cap *= 2;
    }
    t->cand[t->nc++] = (Cand){d, pos};
}

/* Rows pend[0 .. np) (entry = position) through keep and their exact
 * distances into top. With several, their row headers and then their
 * vectors are prefetched first, so the misses overlap. */
static bool top_rows(const Ivf *ix, int col, const float *q, uint32_t dims, IvfKeep keep, void *ud, Top *top,
                     const uint32_t *pend, int np) {
    if (np > 1) {
        for (int i = 0; i < np; i++) __builtin_prefetch(ix->ent[pend[i]].row);
        for (int i = 0; i < np; i++) {
            const char *v = (const char *)ix->ent[pend[i]].row->vals[col].u.v;
            for (uint32_t o = 0; o < dims * 4; o += 64) __builtin_prefetch(v + o);
        }
    }
    for (int i = 0; i < np; i++) {
        const IvfEntry *e = &ix->ent[pend[i]];
        if (keep) {
            bool err = false;
            if (!keep(ud, e->pos, &err)) {
                if (err) return false;
                continue;
            }
        }
        Value v = e->row->vals[col];
        double d;
        if (ix->l2) {
            d = distance_l2(v.u.v, q, dims);
        } else if (!distance_cosine(v.u.v, q, dims, &d)) {
            return false;
        }
        top_add(top, d, e->pos);
    }
    return true;
}

bool ivf_search(Ivf *ix, const Table *t, int col, const float *q, uint32_t dims, size_t k, IvfKeep keep, void *ud,
                Arena *a, uint32_t **pos, size_t *n, IvfStats *st, const struct VcQuery *vq) {
    memset(st, 0, sizeof *st);
    ivf_sync(ix, t, col);
    if (ix->nbad || dims != ix->dims) return false; /* NULL distances sort first: scan */
    st->lists = (size_t)ix->nlist;
    *pos = NULL;
    *n = 0;
    if (k == 0) return true;
    /* the query as the index sees it */
    float *qn = arena_alloc_raw(a, sizeof(float) * (dims + 1));
    if (ix->l2) {
        memcpy(qn, q, sizeof(float) * dims);
    } else {
        double ss = 0;
        for (uint32_t i = 0; i < dims; i++) ss += (double)q[i] * q[i];
        if (!(ss > 0)) return false; /* every distance NULL */
        for (uint32_t i = 0; i < dims; i++) qn[i] = (float)(q[i] / sqrt(ss));
    }
    Order *ord = arena_alloc_raw(a, sizeof(Order) * (size_t)(ix->nlist + 1));
    double qq = dotf(qn, qn, dims);
    float *qc = arena_alloc_raw(a, sizeof(float) * (size_t)(ix->nlist + 4));
    /* qc[c] within qerr[c] of q·c (0 for the f32 products: their rounding
     * is in the slack below) */
    double eq = 0, nqb = 0;
    if (ix->cent16) {
        uint16_t *qb = arena_alloc_raw(a, sizeof(uint16_t) * ix->dpad);
        bf16_row(qn, dims, ix->dpad, qb, &eq, &nqb);
        dots_bf16(qb, ix->cent16, ix->dpad, ix->nlist, qc);
    } else {
        int c4 = 0;
        for (; c4 + 4 <= ix->nlist; c4 += 4) {
            const float *cs[4];
            for (int j = 0; j < 4; j++) cs[j] = ix->cent + (size_t)(c4 + j) * dims;
            dot4(qn, cs, dims, qc + c4);
        }
        for (; c4 < ix->nlist; c4++) qc[c4] = dotf(qn, ix->cent + (size_t)c4 * dims, dims);
    }
    for (int c = 0; c < ix->nlist; c++) {
        /* |q − c|² = |q|² + |c|² − 2 q·c (float dot products; slack below);
         * bf16: q·c = q̃·c̃ + (q − q̃)·c + q̃·(c − c̃), so |q·c − q̃·c̃| ≤
         * |q − q̃||c| + |q̃||c − c̃| (Cauchy–Schwarz), plus the f32 sums'
         * rounding of q̃·c̃ (< 64 · 2^-24 · |q̃||c̃|) */
        double err = 0;
        if (ix->cent16) {
            double nc = sqrt((double)ix->cnorm[c]) * (1 + 1e-6);
            err = eq * nc + nqb * ix->cerr[c] + 4e-6 * nqb * (nc + ix->cerr[c]);
        }
        double d2lo = qq + ix->cnorm[c] - 2.0 * (qc[c] + err), d2hi = qq + ix->cnorm[c] - 2.0 * (qc[c] - err);
        double dlo = sqrt(d2lo > 0 ? d2lo : 0), dhi = sqrt(d2hi > 0 ? d2hi : 0);
        double lb = dlo - ix->lists[c].radius - 1e-4;
        if (lb < 0) lb = 0;
        /* as a distance of the metric: cosine = |x̂ − q̂|² / 2 */
        ord[c] = (Order){ix->l2 ? lb : lb * lb / 2, dlo, dhi, c};
    }
    ord_heapify(ord, ix->nlist);
    int nord = ix->nlist;
    /* Before reading any row: each list's k members nearest its centroid
     * are within dqc + r[k−1] of the query, so the k-th distance is at
     * most the smallest such sum; if even the rows that bound leaves
     * (annuli) are many, the query is far from every cluster: scan. */
    if (!keep) {
        double u = INFINITY;
        for (int c = 0; c < ix->nlist; c++) {
            const IvfList *L = &ix->lists[ord[c].list];
            if (L->n >= k && ord[c].dhi + L->r[k - 1] < u) u = ord[c].dhi + L->r[k - 1];
        }
        if (u < INFINITY && annulus_rows(ix, ord, ix->nlist, ix->l2 ? u : u * u / 2) > ix->nent / 4) {
            return false;
        }
    }
    Top top = {arena_alloc_raw(a, sizeof(double) * (k + 1)), 0, k, NULL, 0, 64, a};
    top.cand = arena_alloc_raw(a, sizeof(Cand) * top.cap);
    size_t cap_rows = ix->nent * 2 / 5; /* past this a parallel scan is faster */
    bool estimated = false;
    uint32_t pend[IVF_BATCH];
    while (nord > 0) {
        if (st->rows_tested > cap_rows) return false;
        double kth = top.hn == k ? top.h[0] : INFINITY;
        if (!estimated && top.hn == k && st->rows_tested > ix->nent / 16) {
            /* many rows tested already: how many could still be closer?
             * A query far from every cluster (the bounds prune little) is
             * left to the parallel scan */
            estimated = true;
            if (st->rows_tested + annulus_rows(ix, ord, nord, kth) > ix->nent / 4) return false;
        }
        /* slack for the float rounding of centroids, radii and copies */
        if (ord[0].lb > kth + 1e-6 + 1e-6 * kth) break;
        Order cur = ord_pop(ord, &nord);
        IvfList *L = &ix->lists[cur.list];
        st->lists_scanned++;
        if (vq && !L->cok) list_copy(L, vq->vc, dims);
        /* only members whose distance to the centroid is within the k-th
         * (as an L2 distance of the index's vectors, with slack) of the
         * query's can be closer than it */
        uint32_t m0 = 0, m1 = L->n;
        if (top.hn == k) {
            double kl2 = (ix->l2 ? kth : sqrt(2 * kth)) * (1 + 1e-6) + 1e-4;
            double lo = cur.dlo - kl2, hi = cur.dhi + kl2;
            uint32_t a0 = 0, b0 = L->n;
            while (a0 < b0) {
                uint32_t mid = (a0 + b0) / 2;
                if (L->r[mid] < lo) a0 = mid + 1;
                else b0 = mid;
            }
            m0 = a0;
            while (m1 > m0 && L->r[m1 - 1] > hi) m1--;
        }
        int np = 0;
        for (uint32_t m = m0; m < m1; m++) {
            /* entry e is row position e (ent[e].pos == e, ivf_sync): the
             * bound needs no read of ent, a miss per member otherwise */
            uint32_t epos = L->ent[m];
            st->rows_tested++;
            if (vq) { /* the int8 bound first (the list's copy, read in sequence): most members never touch their row */
                if (top.hn == k) {
                    float lb, ub;
                    const CopyRow *cr = &L->crow[m];
                    VcRow r = {NULL, cr->inv, cr->err, cr->csum, cr->norm2};
                    vcache_bound_copy(vq, L->cc + (size_t)m * dims, &r, &lb, &ub);
                    if ((double)lb > top.h[0]) continue; /* farther than the k-th, not even tied */
                }
                /* rows that pass wait in a small batch while their entry,
                 * row header and vector arrive (scattered rows: ~2.6k
                 * cycles each when read one after another) */
                __builtin_prefetch(&ix->ent[epos]);
                pend[np++] = epos;
                if (np == IVF_BATCH) {
                    if (!top_rows(ix, col, q, dims, keep, ud, &top, pend, np)) return false;
                    np = 0;
                }
                continue;
            }
            if (m + 4 < m1) __builtin_prefetch(ix->ent[L->ent[m + 4]].row->vals[col].u.v);
            if (!top_rows(ix, col, q, dims, keep, ud, &top, &epos, 1)) return false;
        }
        if (np && !top_rows(ix, col, q, dims, keep, ud, &top, pend, np)) return false;
    }
    size_t hn = top.hn, nc = top.nc;
    double *h = top.h;
    Cand *cand = top.cand;
    double kth = hn == k ? h[0] : INFINITY;
    uint32_t *out = arena_alloc_raw(a, sizeof(uint32_t) * (nc + 1));
    size_t no = 0;
    for (size_t i = 0; i < nc; i++) {
        if (cand[i].d <= kth) out[no++] = cand[i].pos;
    }
    qsort(out, no, sizeof *out, by_pos);
    *pos = out;
    *n = no;
    return true;
}
