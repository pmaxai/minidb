/* Vector index method `ivf`: see ivf.h. */
#include "ivf_int.h"

#include "amx.h"
#include "threads.h"
#include "vcache.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "bigmem.h"
#include "distance.h"
#include "neon.h"
#include "util.h"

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

float (*ivf_dotf)(const float *, const float *, uint32_t) = NULL;
#ifdef HAVE_X86
static bool use_dot4;
#endif

void ivf_dot4(const float *x, const float *const c[4], uint32_t n, float out[4]) {
#ifdef HAVE_X86
    if (use_dot4 && n % 8 == 0) {
        dot4_avx2(x, c, n, out);
        return;
    }
#endif
#ifdef HAVE_NEON
    neon_dot4(x, c, n, out);
#else
    for (int i = 0; i < 4; i++) out[i] = ivf_dotf(x, c[i], n);
#endif
}

void ivf_dots(const float *x, const float *m, uint32_t dims, int n, float *out) {
    int i = 0;
    for (; i + 4 <= n; i += 4) {
        const float *c[4];
        for (int j = 0; j < 4; j++) c[j] = m + (size_t)(i + j) * dims;
        ivf_dot4(x, c, dims, out + i);
    }
    for (; i < n; i++) out[i] = ivf_dotf(x, m + (size_t)i * dims, dims);
}

void ivf_pick(void) {
    if (ivf_dotf) return;
    (void)distance_method(); /* resolved before threads use it */
    ivf_dotf = dot_scalar;
#ifdef HAVE_X86
    if (__builtin_cpu_supports("avx2") && __builtin_cpu_supports("fma")) ivf_dotf = dot_avx2, use_dot4 = true;
#endif
#ifdef HAVE_NEON
    ivf_dotf = neon_dot;
#endif
}

bool ivf_row_vec(const Row *r, int col, uint32_t dims, bool l2, float *out) {
    Value v = r->vals[col];
    if (v.type != VT_VECTOR || v.n != dims) return false;
    if (l2) {
        memcpy(out, v.u.v, sizeof(float) * dims);
        return true;
    }
    float ss = ivf_dotf(v.u.v, v.u.v, dims);
    if (!(ss > 0) || !isfinite(ss)) return false;
    float inv = (float)(1.0 / sqrt((double)ss));
    for (uint32_t i = 0; i < dims; i++) out[i] = v.u.v[i] * inv;
    return true;
}

/* Nearest centroid: max dot product for unit vectors, else min |c|² − 2x·c. */
uint32_t ivf_nearest(const Ivf *ix, const float *x, const float *cnorm) {
    uint32_t best = 0;
    float bs = -INFINITY;
    for (int c = 0; c < ix->nlist; c++) {
        float d = ivf_dotf(x, ix->cent + (size_t)c * ix->dims, ix->dims);
        float s = ix->l2 ? 2 * d - cnorm[c] : d;
        if (s > bs) bs = s, best = (uint32_t)c;
    }
    return best;
}

enum { PROBE = 3 };

/* The nearest centroid among those of x's PROBE nearest coarse groups. */
static uint32_t nearest_fast(const Ivf *ix, const float *x, const float *cnorm, const float *gnorm) {
    if (!ix->coarse) return ivf_nearest(ix, x, cnorm);
    int top[PROBE];
    float ts[PROBE];
    int nt = 0;
    for (int g = 0; g < ix->ncoarse; g++) {
        float d = ivf_dotf(x, ix->coarse + (size_t)g * ix->dims, ix->dims);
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
            ivf_dot4(x, c4, ix->dims, d4);
            for (int j = 0; j < 4; j++) {
                uint32_t c = ix->gmem[m + j];
                float s = ix->l2 ? 2 * d4[j] - cnorm[c] : d4[j];
                if (s > bs) bs = s, best = c;
            }
        }
        for (; m < end; m++) {
            uint32_t c = ix->gmem[m];
            float d = ivf_dotf(x, ix->cent + (size_t)c * ix->dims, ix->dims);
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
    LabelJob *jobs = xmalloc(sizeof *jobs * (size_t)nt);
    for (int k = 0; k < nt; k++) {
        size_t lo = n * (size_t)k / (size_t)nt, hi = n * (size_t)(k + 1) / (size_t)nt;
        jobs[k] = (LabelJob){C, bias, x + lo * dims, hi - lo, dims, lab + lo};
    }
    threads_run(jobs, sizeof *jobs, nt, label_run);
    free(jobs);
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
        cnorm[c] = ivf_dotf(p, p, ix->dims);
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

void ivf_bf16_row(const float *x, uint32_t n, uint32_t pad, uint16_t *out, double *err, double *norm) {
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

void ivf_dots_bf16(const uint16_t *q, const uint16_t *C, uint32_t pad, int n, float *out) {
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
        ivf_bf16_row(ix->cent + (size_t)c * ix->dims, ix->dims, ix->dpad, ix->cent16 + (size_t)c * ix->dpad, &e, &nn);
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
    uint8_t *codes;       /* … its 1-bit code (NULL: none wanted) */
} AssignJob;

/* The code of vector x, todo item i, for list c. */
static inline void code_item(const AssignJob *j, size_t i, const float *x, uint32_t c) {
    const Ivf *ix = j->ix;
    if (j->codes) bits_code(x, ix->cent + (size_t)c * ix->dims, ix->dims, j->codes + i * ix->stride);
}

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
            if (!ivf_row_vec(e->row, j->col, dims, j->ix->l2, xs + (size_t)g * dims)) {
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
            j->dist[at[k]] = distance_l2(x, c, dims); /* (from the differences: exact for members close to it) */
            e->r = (float)j->dist[at[k]];
            code_item(j, at[k], x, lab[k]);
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
        if (!ivf_row_vec(e->row, j->col, j->ix->dims, j->ix->l2, x)) {
            e->list = UINT32_MAX;
            continue;
        }
        e->list = nearest_fast(j->ix, x, j->cnorm, j->gnorm);
        const float *c = j->ix->cent + (size_t)e->list * j->ix->dims;
        j->dist[i] = distance_l2(x, c, j->ix->dims);
        e->r = (float)j->dist[i];
        code_item(j, i, x, e->list);
    }
    free(x);
    return NULL;
}

static int ncpu(void) { return threads_max(); }

/* Places the entries todo[0..n) in their nearest lists' numbers (e->list)
 * and widens the radii; codes (may be NULL): room for their 1-bit codes. */
static void assign(Ivf *ix, const Table *t, int col, const uint32_t *todo, size_t n, uint8_t *codes) {
    if (!n) return;
    float *cnorm = xmalloc(sizeof(float) * (size_t)(ix->nlist + 1));
    cent_norms(ix, cnorm);
    float *gnorm = xmalloc(sizeof(float) * (size_t)(ix->ncoarse + 1));
    for (int g = 0; g < ix->ncoarse; g++) {
        const float *p = ix->coarse + (size_t)g * ix->dims;
        gnorm[g] = ivf_dotf(p, p, ix->dims);
    }
    double *dist = xmalloc(sizeof(double) * (n + 1));
    float *bias;
    AmxMat *C = cent_tiles(ix, cnorm, &bias);
    int nt = ncpu();
    if ((size_t)nt > n / 2048) nt = (int)(n / 2048);
    if (nt < 1) nt = 1;
    AssignJob *jobs = xmalloc(sizeof *jobs * (size_t)nt);
    for (int k = 0; k < nt; k++) {
        jobs[k] = (AssignJob){ix, t, col, cnorm, gnorm, C, bias, ix->ent, todo, n * (size_t)k / (size_t)nt,
                              n * (size_t)(k + 1) / (size_t)nt, dist, codes};
    }
    threads_run(jobs, sizeof *jobs, nt, assign_run);
    free(jobs);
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
            gn[g] = ivf_dotf(p, p, dims);
        }
        for (int c = 0; c < nl; c++) {
            const float *x = ix->cent + (size_t)c * dims;
            float bs = INFINITY;
            for (int g = 0; g < ng; g++) {
                float d = gn[g] - 2 * ivf_dotf(x, ix->coarse + (size_t)g * dims, dims); /* |x − g|² − |x|² */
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

static void list_r2(Ivf *ix) {
    for (int c = 0; c < ix->nlist; c++) {
        IvfList *L = &ix->lists[c];
        double s = 0;
        for (uint32_t m = 0; m < L->n; m++) s += (double)L->r[m] * L->r[m];
        L->r2 = L->n ? (float)(s / L->n) : 0;
    }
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
        if (L->n > 1) qsort(tmp, L->n, sizeof(RSort), by_r);
        for (uint32_t m = 0; m < L->n; m++) L->ent[m] = tmp[m].e, L->r[m] = tmp[m].r;
        L->cap = L->n; /* (the codes get no more room than that) */
    }
    free(tmp);
    list_r2(ix);
}

/* Room for cap members' 1-bit codes, those there are kept. */
static void bits_room(const Ivf *ix, IvfList *L, uint32_t cap) {
    void *mem = mem_alloc((size_t)cap * ix->stride + 64);
    uint8_t *at = (uint8_t *)mem + (64 - (uintptr_t)mem % 64) % 64;
    if (L->bits) memcpy(at, L->bits, (size_t)L->n * ix->stride);
    mem_free(L->bits_mem);
    L->bits_mem = mem;
    L->bits = at;
}

typedef struct CodeJob {
    Ivf *ix;
    int col;
    const uint8_t *codes; /* of all entries, or NULL: made here */
    int from, to;
} CodeJob;

static void *code_run(void *arg) {
    CodeJob *j = arg;
    Ivf *ix = j->ix;
    float *x = xmalloc(sizeof(float) * (ix->dims + 1));
    for (int c = j->from; c < j->to; c++) {
        IvfList *L = &ix->lists[c];
        if (!L->n) continue;
        uint32_t n = L->n;
        L->n = 0; /* (nothing to keep) */
        bits_room(ix, L, L->cap);
        L->n = n;
        for (uint32_t m = 0; m < n; m++) {
            uint8_t *out = L->bits + (size_t)m * ix->stride;
            if (j->codes) {
                if (m + 8 < n) __builtin_prefetch(j->codes + (size_t)L->ent[m + 8] * ix->stride);
                memcpy(out, j->codes + (size_t)L->ent[m] * ix->stride, ix->stride);
            } else {
                if (m + 2 < n) {
                    const char *v = (const char *)ix->ent[L->ent[m + 2]].row->vals[j->col].u.v;
                    for (uint32_t o = 0; o < ix->dims * 4; o += 64) __builtin_prefetch(v + o);
                }
                ivf_row_vec(ix->ent[L->ent[m]].row, j->col, ix->dims, ix->l2, x);
                bits_code(x, ix->cent + (size_t)c * ix->dims, ix->dims, out);
            }
        }
    }
    free(x);
    return NULL;
}

/* The 1-bit codes of every list's members, on all cores. */
static void code_lists(Ivf *ix, int col, const uint8_t *codes) {
    int nt = ncpu();
    if ((size_t)nt > ix->nent / 4096) nt = (int)(ix->nent / 4096);
    if (nt < 1) nt = 1;
    CodeJob *jobs = xmalloc(sizeof *jobs * (size_t)nt);
    size_t acc = 0;
    int c = 0;
    for (int k = 0; k < nt; k++) { /* shares of about equal member counts */
        jobs[k] = (CodeJob){ix, col, codes, c, c};
        size_t goal = ix->nent * (size_t)(k + 1) / (size_t)nt;
        while (c < ix->nlist && (acc < goal || k == nt - 1)) acc += ix->lists[c++].n;
        jobs[k].to = c;
    }
    threads_run(jobs, sizeof *jobs, nt, code_run);
    free(jobs);
}

/* L's members' int8 codes and numbers in member order, from the
 * column's copy vc (up to date for the table: codes depend only on the
 * row's vector). */
void ivf_list_copy(IvfList *L, const VCache *vc, uint32_t d) {
    if (L->n > L->ccap) {
        L->ccap = L->n + L->n / 4 + 8;
        mem_free(L->cc);
        L->cc = mem_alloc((size_t)L->ccap * d);
        L->crow = mem_realloc(L->crow, sizeof(CopyRow) * L->ccap);
    }
    for (uint32_t m = 0; m < L->n; m++) {
        if (m + 8 < L->n) vcache_prefetch(vc, L->ent[m + 8]);
        VcRow r;
        vcache_row(vc, L->ent[m], &r);
        memcpy(L->cc + (size_t)m * d, r.codes, d);
        L->crow[m] = (CopyRow){r.inv, r.err, r.csum, r.norm2};
    }
    __atomic_store_n(&L->cok, true, __ATOMIC_RELEASE);
}

typedef struct CopyJob {
    Ivf *ix;
    const VCache *vc;
    int from, to;
} CopyJob;

static void *copy_run(void *arg) {
    CopyJob *j = arg;
    for (int c = j->from; c < j->to; c++) ivf_list_copy(&j->ix->lists[c], j->vc, j->ix->dims);
    return NULL;
}

/* Every list's code copy, on all cores (a scattered gather: memory
 * latency, so the cores add up). */
static void copy_lists(Ivf *ix, const VCache *vc) {
    int nt = ncpu();
    if ((size_t)nt > ix->nent / 4096) nt = (int)(ix->nent / 4096);
    if (nt < 1) nt = 1;
    CopyJob *jobs = xmalloc(sizeof *jobs * (size_t)nt);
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
    threads_run(jobs, sizeof *jobs, nt, copy_run);
    free(jobs);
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
#ifdef HAVE_NEON
    neon_add_f64(a, x, n);
#else
    for (uint32_t d = 0; d < n; d++) a[d] += x[d];
#endif
}

static void finish_centroids(Ivf *ix) {
    build_coarse(ix); /* (rows added later go to the nearest centroid of their nearest groups; searches
                       * bound whole groups before scoring their centroids) */
    ix->cnorm = xmalloc(sizeof(float) * (size_t)(ix->nlist + 1));
    cent_norms(ix, ix->cnorm);
    cent_bf16(ix);
    ix->lists = xcalloc((size_t)ix->nlist, sizeof(IvfList));
}

Ivf *ivf_shell(uint32_t dims, bool l2, int nlist, const float *cent) {
    ivf_pick();
    Ivf *ix = xcalloc(1, sizeof *ix);
    ix->dims = dims;
    ix->l2 = l2;
    ix->nlist = nlist;
    size_t bytes = sizeof(float) * (size_t)nlist * dims;
    ix->cent = xmalloc(bytes);
    memcpy(ix->cent, cent, bytes);
    finish_centroids(ix);
    return ix;
}

void ivf_place(Ivf *ix, const Table *t, int col, const uint32_t *todo, size_t n) {
    uint8_t *codes = ix->stride && n == ix->nent ? mem_alloc(n * ix->stride + 1) : NULL;
    assign(ix, t, col, todo, n, codes); /* (while the vectors are in the processor's cache) */
    fill_lists(ix);
    if (ix->stride) code_lists(ix, col, codes);
    mem_free(codes);
}

Ivf *ivf_build(const Table *t, int col, bool l2, int nlist, bool codes) {
    ivf_pick();
    uint32_t dims = (uint32_t)t->cols[col].vec_dims;
    size_t n = t->rows.len;
    if (dims == 0 || n == 0 || n > UINT32_MAX) return NULL;
    Ivf *ix = xcalloc(1, sizeof *ix);
    ix->dims = dims;
    ix->l2 = l2;
    if (codes && n >= IVF_EST_ROWS) ix->stride = bits_stride(dims);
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
        if (ivf_row_vec(t->rows.items[r], col, dims, l2, sample + got * dims)) got++;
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
                gnorm[g] = ivf_dotf(p, p, dims);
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
    finish_centroids(ix);
    ix->ent = mem_alloc(sizeof(IvfEntry) * (n + 1));
    ix->nent = n;
    uint32_t *todo = xmalloc(sizeof(uint32_t) * (n + 1));
    for (size_t i = 0; i < n; i++) {
        Row *r = t->rows.items[i];
        row_ref(r);
        ix->ent[i] = (IvfEntry){r->rowid, r, (uint32_t)i, UINT32_MAX, 0};
        todo[i] = (uint32_t)i;
    }
    ivf_place(ix, t, col, todo, n);
    free(todo);
    /* the lists' code copies now (a scattered pass over the int8 copy, as
     * the first query of every list would make) */
    VCache *vc = vcache_peek((Table *)t, col, l2);
    if (vc) copy_lists(ix, vc);
    ix->version = t->version;
    ix->nrows = n;
    return ix;
}

void ivf_in_set(Ivf *ix, struct CacheSet *cs) { ix->cset = cs; }

void ivf_free(Ivf *ix) {
    if (!ix) return;
    for (int c = 0; c < ix->nlist; c++) {
        free(ix->lists[c].ent);
        free(ix->lists[c].r);
        mem_free(ix->lists[c].cc);
        mem_free(ix->lists[c].crow);
        mem_free(ix->lists[c].bits_mem);
    }
    free(ix->lists);
    free(ix->cent);
    free(ix->cnorm);
    free(ix->cent16);
    free(ix->cerr);
    free(ix->curve);
    ivf_est_free(ix->est);
    free_coarse(ix);
    for (size_t e = 0; e < ix->nent; e++) row_unref(ix->ent[e].row);
    mem_free(ix->ent);
    free(ix);
}

/* ---- upkeep ---- */

/* Member e (with distance r and 1-bit code) into list L, keeping it sorted
 * by r. */
static void list_insert(const Ivf *ix, IvfList *L, uint32_t e, float r, const uint8_t *code) {
    L->cok = false;
    if (L->n == L->cap) {
        L->cap += L->cap / 4 + 16;
        L->ent = xrealloc(L->ent, sizeof(uint32_t) * L->cap);
        L->r = xrealloc(L->r, sizeof(float) * L->cap);
        if (code) bits_room(ix, L, L->cap);
    }
    uint32_t lo = 0, hi = L->n;
    while (lo < hi) {
        uint32_t mid = (lo + hi) / 2;
        if (L->r[mid] <= r) lo = mid + 1;
        else hi = mid;
    }
    memmove(L->ent + lo + 1, L->ent + lo, sizeof(uint32_t) * (L->n - lo));
    memmove(L->r + lo + 1, L->r + lo, sizeof(float) * (L->n - lo));
    if (code) {
        size_t w = ix->stride;
        memmove(L->bits + (lo + 1) * w, L->bits + lo * w, w * (L->n - lo));
        memcpy(L->bits + lo * w, code, w);
    }
    L->ent[lo] = e;
    L->r[lo] = r;
    L->n++;
}

bool ivf_in_sync(const Ivf *ix, const Table *t) { return ix->version == t->version && ix->nrows == t->rows.len; }

void ivf_sync(Ivf *ix, const Table *t, int col) {
    if (ivf_in_sync(ix, t)) return;
    size_t n = t->rows.len;
    bool ordered = true;
    for (size_t i = 1; i < n && ordered; i++) ordered = t->rows.items[i - 1]->rowid < t->rows.items[i]->rowid;
    IvfEntry *ne = mem_alloc(sizeof(IvfEntry) * (n + 1));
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
        row_ref(r);
        todo[ntodo++] = (uint32_t)i;
    }
    /* the lists keep their order: members renumbered, the gone dropped */
    for (int c = 0; c < ix->nlist; c++) {
        IvfList *L = &ix->lists[c];
        uint32_t o = 0;
        for (uint32_t m = 0; m < L->n; m++) {
            uint32_t e = map[L->ent[m]];
            if (e == UINT32_MAX) continue;
            if (ix->stride && o != m) memcpy(L->bits + o * ix->stride, L->bits + m * ix->stride, ix->stride);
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
    mem_free(ix->ent);
    ix->ent = ne;
    ix->nent = n;
    uint8_t *codes = ix->stride ? mem_alloc(ntodo * ix->stride + 1) : NULL;
    assign(ix, t, col, todo, ntodo, codes);
    ix->nbad = 0;
    for (size_t i = 0; i < ntodo; i++) {
        const IvfEntry *e = &ix->ent[todo[i]];
        if (e->list == UINT32_MAX) ix->nbad++;
        else list_insert(ix, &ix->lists[e->list], todo[i], e->r, codes ? codes + i * ix->stride : NULL);
    }
    mem_free(codes);
    free(todo);
    list_r2(ix);
    ix->version = t->version;
    ix->nrows = n;
}

