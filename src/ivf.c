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
    const float ss = ivf_dotf(v.u.v, v.u.v, dims);
    if (l2) {
        if (!(ss < IVF_LARGE)) return false;
        memcpy(out, v.u.v, sizeof(float) * dims);
        return true;
    }
    if (!(ss > 1e-30f) || !isfinite(ss)) return false; /* (less: a sum of squares that floats lose) */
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

/* x's squared distance to a centroid from the score that chose it (x·c for
 * cosine, where both have unit length; else 2 x·c − |c|²). */
static inline float score_r2(const Ivf *ix, const float *x, float score) {
    return ix->l2 ? ivf_dotf(x, x, ix->dims) - score : 2 - 2 * score;
}

/* The nearest centroid among those of x's PROBE nearest coarse groups, and
 * its score (NULL: not wanted). */
static uint32_t nearest_fast(const Ivf *ix, const float *x, const float *cnorm, const float *gnorm, float *score) {
    if (!ix->coarse) {
        if (score) *score = INFINITY; /* (every centroid was tried: nothing to check) */
        return ivf_nearest(ix, x, cnorm);
    }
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
    if (score) *score = bs;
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
/* Rows are read this far ahead of the loop (the processor's own
 * prefetching stops at every 4 KB: 2000 centroids 77 -> 60 µs). */
enum { AHEAD = 48 * 64 };

BF16_FN static void dots_bf16_x86(const uint16_t *q, const uint16_t *C, uint32_t pad, int n, float *out) {
    int c = 0;
    for (; c + 4 <= n; c += 4) {
        const uint16_t *p = C + (size_t)c * pad;
        __m512 a0 = _mm512_setzero_ps(), a1 = a0, a2 = a0, a3 = a0;
        for (uint32_t i = 0; i < pad; i += 32) {
            for (int j = 0; j < 4; j++) _mm_prefetch((const char *)(p + (size_t)j * pad + i) + AHEAD, _MM_HINT_T0);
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

static void set_lengths(Ivf *ix) {
    ix->cnr = xmalloc(sizeof(float) * (size_t)(ix->nlist + 1));
    for (int c = 0; c < ix->nlist; c++) ix->cnr[c] = nextafterf((float)(sqrt((double)ix->cnorm[c]) * (1 + 1e-6)), INFINITY);
}

/* The short copies of the centroids for search: in bf16 (only with AVX-512
 * BF16; up to 2^-9 relative rounding per element, covered by cerr in the
 * bounds), and in 8 bits where their products are quick (ivf_bytes.c).
 * MINIDB_IVF_F32_CENTROIDS=1 keeps the f32 pass (for measurements). */
static void cent_bf16(Ivf *ix) {
    if (getenv("MINIDB_IVF_F32_CENTROIDS")) return;
#ifdef HAVE_X86
    if (!__builtin_cpu_supports("avx512bf16")) return;
    ix->dpad = (ix->dims + 31) / 32 * 32;
    ix->cent16 = xmalloc(sizeof(uint16_t) * (size_t)ix->nlist * ix->dpad);
    ix->cerr = xmalloc(sizeof(float) * (size_t)(ix->nlist + 1));
    for (int c = 0; c < ix->nlist; c++) {
        double e, nn;
        ivf_bf16_row(ix->cent + (size_t)c * ix->dims, ix->dims, ix->dpad, ix->cent16 + (size_t)c * ix->dpad, &e, &nn);
        ix->cerr[c] = nextafterf((float)e, INFINITY);
    }
#endif
    if (ix->cent16) set_lengths(ix);
    if (getenv("MINIDB_IVF_BF16_CENTROIDS")) return; /* (the bf16 pass, for measurements) */
    ix->cent8 = ivf_bytes_make(ix->cent, ix->nlist, ix->dims, false);
    if (!ix->cent8) return;
    ix->cerr8 = xmalloc(sizeof(float) * (size_t)(ix->nlist + 1));
    for (int c = 0; c < ix->nlist; c++) {
        ix->cerr8[c] = nextafterf((float)ivf_bytes_err(ix->cent8, c, ix->cent + (size_t)c * ix->dims), INFINITY);
    }
    if (!ix->cnr) set_lengths(ix);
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
    uint8_t *codes;       /* … its short codes (NULL: none wanted) */
    bool exact;           /* without C: every centroid tried (else those of near groups) */
    float far2;           /* … and, if > 0, for the rows farther than this (squared) from the one found there */
} AssignJob;

/* Todo item i, vector x, goes into list c. */
static inline void place_item(const AssignJob *j, size_t i, const float *x, uint32_t c) {
    const Ivf *ix = j->ix;
    const float *cent = ix->cent + (size_t)c * ix->dims;
    IvfEntry *e = &j->ent[j->todo[i]];
    e->list = c;
    if (j->codes) {
        uint8_t *out = j->codes + i * (ix->stride + ix->stride2);
        j->dist[i] = (double)bits_code(x, cent, ix->rel + (size_t)c * ix->dims, ix->rnorm[c], ix->dims, out, out + ix->stride);
    } else {
        j->dist[i] = distance_l2(x, cent, ix->dims); /* (from the differences: exact for members close to it) */
    }
    e->r = (float)j->dist[i];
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
        for (int k = 0; k < g; k++) place_item(j, at[k], xs + (size_t)k * dims, lab[k]);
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
    bool checking = j->far2 > 0;
    size_t checked = 0, moved = 0;
    for (size_t i = j->lo; i < j->hi; i++) {
        IvfEntry *e = &j->ent[j->todo[i]];
        if (!ivf_row_vec(e->row, j->col, j->ix->dims, j->ix->l2, x)) {
            e->list = UINT32_MAX;
            continue;
        }
        if (j->exact) {
            place_item(j, i, x, ivf_nearest(j->ix, x, j->cnorm));
            continue;
        }
        float score;
        uint32_t c = nearest_fast(j->ix, x, j->cnorm, j->gnorm, &score);
        /* Its nearest centroid may belong to a coarse group that is not among
         * the row's nearest (1M bench rows, 2000 lists in 44 groups: 237
         * rows, which lay 1.3 from their centroids instead of 0.45 and
         * widened the radii of 61 lists so far that no bound excluded these
         * lists any more). A row unusually far from the centroid found is
         * therefore tried against all; where that seldom finds another one
         * (data with rows far from every centroid) it is given up. */
        if (checking && score_r2(j->ix, x, score) > j->far2) {
            const uint32_t all = ivf_nearest(j->ix, x, j->cnorm);
            checked++;
            if (all != c) moved++, c = all;
            if (checked >= 64 && moved * 8 < checked && checked * 100 > i - j->lo + 1) checking = false;
        }
        place_item(j, i, x, c);
    }
    free(x);
    return NULL;
}

static int ncpu(void) { return threads_max(); }

/* The squared distance to the centroid found among the near groups' beyond
 * which a row is tried against all centroids (assign_run): FAR times what
 * rows have on average (ix->typ2 from the build's sample, else from the
 * lists); 0: no such check (MINIDB_IVF_PLACE=fast, or nothing known). */
enum { FAR = 3 };
static float far_from(Ivf *ix) {
    static int wanted = -1; /* (read once; the same for every index and thread) */
    int on = __atomic_load_n(&wanted, __ATOMIC_RELAXED);
    if (on < 0) {
        const char *env = getenv("MINIDB_IVF_PLACE");
        on = !(env && strcmp(env, "fast") == 0);
        __atomic_store_n(&wanted, on, __ATOMIC_RELAXED);
    }
    if (!on) return 0;
    if (!(ix->typ2 > 0) && ix->lists) {
        double sum = 0, rows = 0;
        for (int c = 0; c < ix->nlist; c++) sum += (double)ix->lists[c].r2 * ix->lists[c].n, rows += ix->lists[c].n;
        if (rows > 0) ix->typ2 = (float)(sum / rows);
    }
    return ix->typ2 > 0 ? FAR * ix->typ2 : 0;
}

void ivf_assign(Ivf *ix, const Table *t, int col, const uint32_t *todo, size_t n, uint8_t *codes) {
    if (!n) return;
    /* the centroids are final once their norms are kept: so are their tiles
     * (an INSERT into an indexed table does not pack them again) */
    const bool kept = ix->cnorm != NULL;
    float *cnorm = kept ? ix->cnorm : xmalloc(sizeof(float) * (size_t)(ix->nlist + 1));
    if (!kept) cent_norms(ix, cnorm);
    if (kept && !ix->ctiles_made) {
        ix->ctiles = cent_tiles(ix, cnorm, &ix->cbias);
        ix->ctiles_made = true;
    }
    float *bias = kept ? ix->cbias : NULL;
    AmxMat *C = kept ? ix->ctiles : cent_tiles(ix, cnorm, &bias);
    const bool few = !C && n < 64; /* (without tiles: every centroid tried for a few rows) */
    float *gnorm = xmalloc(sizeof(float) * (size_t)(ix->ncoarse + 1));
    for (int g = 0; g < ix->ncoarse && !few; g++) {
        const float *p = ix->coarse + (size_t)g * ix->dims;
        gnorm[g] = ivf_dotf(p, p, ix->dims);
    }
    double *dist = xmalloc(sizeof(double) * (n + 1));
    int nt = ncpu();
    if ((size_t)nt > n / 2048) nt = (int)(n / 2048);
    if (nt < 1) nt = 1;
    const float far2 = !C && !few && ix->coarse ? far_from(ix) : 0;
    AssignJob *jobs = xmalloc(sizeof *jobs * (size_t)nt);
    for (int k = 0; k < nt; k++) {
        jobs[k] = (AssignJob){ix, t, col, cnorm, gnorm, C, bias, ix->ent, todo, n * (size_t)k / (size_t)nt,
                              n * (size_t)(k + 1) / (size_t)nt, dist, codes, few, far2};
    }
    threads_run(jobs, sizeof *jobs, nt, assign_run);
    free(jobs);
    for (size_t i = 0; i < n; i++) {
        const IvfEntry *e = &ix->ent[todo[i]];
        if (e->list != UINT32_MAX) ivf_raise(ix, e->list, dist[i]);
    }
    free(dist);
    if (!kept) {
        amx_free(C);
        free(bias);
        free(cnorm);
    }
    free(gnorm);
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
            lab[c] = 0; /* (numbers so large that their squares overflow are near nothing) */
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

static void centre(Ivf *ix) {
    const size_t d = ix->dims, n = (size_t)ix->nlist;
    ix->from = xcalloc(d + 1, sizeof(float));
    ix->rel = xmalloc(sizeof(float) * (n * d + 1));
    ix->rnorm = xmalloc(sizeof(float) * (n + 1));
    for (size_t i = 0; i < n * d; i++) ix->from[i % d] += ix->cent[i];
    for (size_t i = 0; i < d; i++) ix->from[i] /= (float)n;
    memcpy(ix->rel, ix->cent, sizeof(float) * n * d);
    for (size_t c = 0; c < n; c++) {
        ivf_minus(ix->rel + c * d, ix->from, ix->dims);
        ix->rnorm[c] = ivf_dotf(ix->rel + c * d, ix->rel + c * d, ix->dims);
    }
}

static void finish_centroids(Ivf *ix) {
    build_coarse(ix); /* (rows added later go to the nearest centroid of their nearest groups; searches
                       * bound whole groups before scoring their centroids) */
    ix->cnorm = xmalloc(sizeof(float) * (size_t)(ix->nlist + 1));
    cent_norms(ix, ix->cnorm);
    ix->flat = ivf_flat(ix->l2, ix->cnorm, ix->nlist);
    cent_bf16(ix);
    centre(ix);
    ix->lists = xcalloc((size_t)ix->nlist, sizeof(IvfList));
    ix->rad = xcalloc((size_t)ix->nlist + 16, sizeof(float)); /* (read by 16) */
    ix->half = xmalloc(((size_t)ix->nlist + 16) * sizeof(float));
    for (int c = 0; c < ix->nlist + 16; c++) ix->half[c] = 1;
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

void ivf_place(Ivf *ix, const Table *t, int col, const uint32_t *todo, size_t n, const VCache *vc) {
    uint8_t *codes = ix->stride && n == ix->slots.n ? mem_alloc(n * (ix->stride + ix->stride2) + 1) : NULL;
    ivf_assign(ix, t, col, todo, n, codes); /* (while the vectors are in the processor's cache) */
    ivf_lists_make(ix, col, codes, vc);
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
    if (codes && n >= IVF_EST_ROWS) ix->stride = bits_stride(dims), ix->stride2 = bits_stride2(dims);
    const int wanted = nlist;
    size_t some = n, got = 0; /* rows with a vector, about */
    float *sample = NULL;
    for (int pass = 0; pass < 2; pass++) {
        nlist = wanted > 0 ? wanted : (int)(2 * sqrt((double)some));
        if (nlist < 1) nlist = 1;
        if (nlist > 4096) nlist = 4096;
        if ((size_t)nlist > n) nlist = (int)n;
        /* the sample: up to 16 rows per list, spread over the table */
        const size_t want = (size_t)nlist * 16 < some ? (size_t)nlist * 16 : some;
        size_t ns = pass ? (size_t)((double)want * (double)n / (double)some) : want;
        if (ns > n) ns = n;
        sample = xrealloc(sample, sizeof(float) * ns * dims + 1);
        got = 0;
        for (size_t i = 0; i < ns; i++) {
            size_t r = (size_t)((double)i * (double)n / (double)ns);
            if (ivf_row_vec(t->rows.items[r], col, dims, l2, sample + got * dims)) got++;
        }
        if (got * 10 > ns * 9) break;
        some = (size_t)((double)n * (double)(got + 1) / (double)(ns + 1)) + 1; /* (many have none: again, by the others' number) */
        if (some > n) some = n;
    }
    ix->nlist = nlist;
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
    enum { ROUNDS = 5 };
    for (int round = 0; round < ROUNDS; round++) {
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
            double far = 0; /* the rows' squared distances to the centroids found (assign_run checks by them) */
            for (size_t i = 0; i < got; i++) {
                float score;
                lab[i] = nearest_fast(ix, sample + i * dims, cnorm, gnorm, &score);
                if (round == ROUNDS - 1 && ix->coarse) far += score_r2(ix, sample + i * dims, score);
            }
            if (round == ROUNDS - 1 && far > 0) ix->typ2 = (float)(far / (double)got);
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
    ivf_entries(ix, t);
    ix->made_rows = n;
    uint32_t *todo = xmalloc(sizeof(uint32_t) * (n + 1));
    for (size_t i = 0; i < n; i++) todo[i] = (uint32_t)i;
    /* (with the lists' copies of the int8 codes: a scattered pass over the
     * column's copy, as the first query of every list would make) */
    ivf_place(ix, t, col, todo, n, vcache_peek((Table *)t, col, l2));
    free(todo);
    /* (last: its memory after the lists' and their codes', which searches
     * below recall 1 read: made before them, those searches took 10-30%
     * longer, by where the codes then lay) */
    ivf_groups_make(ix);
    return ix;
}

void ivf_in_set(Ivf *ix, struct CacheSet *cs) { ix->cset = cs; }

void ivf_free(Ivf *ix) {
    if (!ix) return;
    ivf_lists_free(ix);
    free(ix->rad);
    free(ix->half);
    free(ix->cent);
    free(ix->cnorm);
    amx_free(ix->ctiles);
    free(ix->cbias);
    free(ix->from);
    free(ix->rel);
    free(ix->rnorm);
    free(ix->cent16);
    free(ix->cerr);
    ivf_bytes_free(ix->cent8);
    free(ix->cerr8);
    free(ix->cnr);
    free(ix->curve);
    ivf_est_free(ix->est);
    free_coarse(ix);
    ivf_groups_free(ix->groups);
    slots_free(&ix->slots);
    mem_free(ix->ent);
    vec_free(&ix->none);
    free(ix);
}
