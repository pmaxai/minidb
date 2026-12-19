/* BERT encoder forward pass: see bert.h. One text or a batch of texts
 * per pass (their rows stacked), products on AMX tiles (bert_amx) or in
 * f32 with an AVX2+FMA dot product when the processor has it. */
#include "bert.h"

#include <limits.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "amx.h"
#include "methods.h"
#include "safetensors.h"
#include "util.h"

#if defined(__x86_64__) || defined(__i386__)
#include <immintrin.h>
#define HAVE_X86 1
#endif

typedef struct BertLayer {
    const float *qw, *qb, *kw, *kb, *vw, *vb, *ow, *ob, *ln1w, *ln1b, *iw, *ib, *o2w, *o2b, *ln2w, *ln2b;
    AmxMat *qa, *ka, *va, *oa, *ia, *o2a; /* method bert_amx: the weights as bf16 tiles (owned) */
} BertLayer;

struct Bert {
    int layers, heads, hidden, inter, maxpos, ntypes, vocab;
    float eps;
    BertPooling pooling;
    const float *wemb, *pemb, *temb, *elnw, *elnb;
    BertLayer *L;
    VEC(float *) owned;
    SafeTensors st;      /* kept mapped: F32 tensors are used in place */
    bool mapped;
    VEC(const float **) slots; /* fields pointing into the mapping */
    VEC(size_t) counts;        /* their sizes in floats */
};

static float dot_scalar(const float *a, const float *b, int n) {
    float s = 0;
    for (int i = 0; i < n; i++) s += a[i] * b[i];
    return s;
}

#ifdef HAVE_X86
__attribute__((target("avx2,fma"))) static float dot_avx2(const float *a, const float *b, int n) {
    __m256 s0 = _mm256_setzero_ps(), s1 = s0, s2 = s0, s3 = s0;
    int i = 0;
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

static float (*dot)(const float *, const float *, int);

#ifdef HAVE_X86
__attribute__((target("avx2,fma"))) static inline float hsum8(__m256 s) {
    __m128 h = _mm_add_ps(_mm256_castps256_ps128(s), _mm256_extractf128_ps(s, 1));
    h = _mm_add_ps(h, _mm_movehl_ps(h, h));
    h = _mm_add_ss(h, _mm_shuffle_ps(h, h, 1));
    return _mm_cvtss_f32(h);
}

/* 4 tokens × 2 outputs per block: each loaded chunk of X feeds two FMAs
 * and each chunk of W four, instead of one FMA per two loads. in must be
 * a multiple of 8 (checked by the caller). */
__attribute__((target("avx2,fma"))) static void linear_avx2(const float *X, int T, int in, const float *W,
                                                           const float *b, int out, int o0, int o1, float *Y) {
    int t = 0;
    for (; t + 4 <= T; t += 4) {
        const float *x0 = X + (size_t)t * (size_t)in, *x1 = x0 + in, *x2 = x1 + in, *x3 = x2 + in;
        int o = o0;
        for (; o + 2 <= o1; o += 2) {
            const float *w0 = W + (size_t)o * (size_t)in, *w1 = w0 + in;
            __m256 a00 = _mm256_setzero_ps(), a01 = a00, a10 = a00, a11 = a00, a20 = a00, a21 = a00, a30 = a00,
                   a31 = a00;
            for (int k = 0; k < in; k += 8) {
                __m256 v0 = _mm256_loadu_ps(w0 + k), v1 = _mm256_loadu_ps(w1 + k);
                __m256 x = _mm256_loadu_ps(x0 + k);
                a00 = _mm256_fmadd_ps(x, v0, a00);
                a01 = _mm256_fmadd_ps(x, v1, a01);
                x = _mm256_loadu_ps(x1 + k);
                a10 = _mm256_fmadd_ps(x, v0, a10);
                a11 = _mm256_fmadd_ps(x, v1, a11);
                x = _mm256_loadu_ps(x2 + k);
                a20 = _mm256_fmadd_ps(x, v0, a20);
                a21 = _mm256_fmadd_ps(x, v1, a21);
                x = _mm256_loadu_ps(x3 + k);
                a30 = _mm256_fmadd_ps(x, v0, a30);
                a31 = _mm256_fmadd_ps(x, v1, a31);
            }
            float *y = Y + (size_t)t * (size_t)out + (size_t)o;
            y[0] = b[o] + hsum8(a00);
            y[1] = b[o + 1] + hsum8(a01);
            y[out] = b[o] + hsum8(a10);
            y[out + 1] = b[o + 1] + hsum8(a11);
            y[2 * out] = b[o] + hsum8(a20);
            y[2 * out + 1] = b[o + 1] + hsum8(a21);
            y[3 * out] = b[o] + hsum8(a30);
            y[3 * out + 1] = b[o + 1] + hsum8(a31);
        }
        for (; o < o1; o++) {
            for (int r = 0; r < 4; r++) {
                Y[(size_t)(t + r) * (size_t)out + (size_t)o] = b[o] + dot(X + (size_t)(t + r) * (size_t)in, W + (size_t)o * (size_t)in, in);
            }
        }
    }
    for (; t < T; t++) {
        for (int o = o0; o < o1; o++) {
            Y[(size_t)t * (size_t)out + (size_t)o] = b[o] + dot(X + (size_t)t * (size_t)in, W + (size_t)o * (size_t)in, in);
        }
    }
}
#endif

static bool use_avx2;
static bool libm_gelu; /* MINIDB_EMBED=bert_f32_erff */

/* c += p * v over n floats (attention: context += weight × value). */
static void axpy_scalar(float *restrict c, const float *restrict v, float p, int n) {
    for (int d = 0; d < n; d++) c[d] += p * v[d];
}

#ifdef HAVE_X86
__attribute__((target("avx2,fma"))) static void axpy_avx2(float *restrict c, const float *restrict v, float p, int n) {
    __m256 pp = _mm256_set1_ps(p);
    int d = 0;
    for (; d + 8 <= n; d += 8) _mm256_storeu_ps(c + d, _mm256_fmadd_ps(pp, _mm256_loadu_ps(v + d), _mm256_loadu_ps(c + d)));
    for (; d < n; d++) c[d] += p * v[d];
}
#endif

static void axpy(float *restrict c, const float *restrict v, float p, int n) {
#ifdef HAVE_X86
    if (use_avx2) {
        axpy_avx2(c, v, p, n);
        return;
    }
#endif
    axpy_scalar(c, v, p, n);
}

static void pick_dot(void) {
    const char *env = getenv("MINIDB_EMBED");
    libm_gelu = env && strcmp(env, "bert_f32_erff") == 0;
    dot = dot_scalar;
#ifdef HAVE_X86
    if (__builtin_cpu_supports("avx2") && __builtin_cpu_supports("fma")) {
        dot = dot_avx2;
        use_avx2 = true;
    }
#endif
}

/* Y[t][o] = b[o] + X[t]·W[o] for outputs o0 ≤ o < o1 (W is out × in, as
 * in a PyTorch Linear). */
static void linear_range(const float *X, int T, int in, const float *W, const float *b, int out, int o0, int o1,
                         float *Y) {
#ifdef HAVE_X86
    if (use_avx2 && in % 8 == 0) {
        linear_avx2(X, T, in, W, b, out, o0, o1, Y);
        return;
    }
#endif
    for (int o = o0; o < o1; o++) {
        const float *w = W + (size_t)o * (size_t)in;
        for (int t = 0; t < T; t++) Y[(size_t)t * (size_t)out + (size_t)o] = b[o] + dot(X + (size_t)t * (size_t)in, w, in);
    }
}

/* Helper threads (one per further core, at most 7; the machine may have
 * only 2 cores), started on first use and stopped by bert_shutdown. A job
 * runs on every helper and on the caller at once; the work inside it is
 * shared through an atomic counter: chunks of the outputs of a big
 * product (linear), or whole texts of bert_embed_many. Code running on a
 * helper, or on the caller during bert_embed_many, never splits products
 * again (tl_nosplit). */
typedef struct PoolJob {
    void (*fn)(void *);
    void *arg;
} PoolJob;

enum { HELPERS_MAX = 7 };

static struct {
    pthread_t th[HELPERS_MAX];
    int n;                 /* helpers running */
    pthread_mutex_t mu;
    pthread_cond_t cv, done;
    unsigned gen;          /* job number: helpers run each new one once */
    int busy;              /* helpers still running the current job */
    bool quit, started, failed;
    PoolJob job;
} pool = {.mu = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER, .done = PTHREAD_COND_INITIALIZER};

static _Thread_local bool tl_nosplit;

static void *pool_main(void *arg) {
    /* the job number when the helper was created: a job posted before it
     * got here is still new to it */
    unsigned seen = (unsigned)(uintptr_t)arg;
    tl_nosplit = true;
    pthread_mutex_lock(&pool.mu);
    for (;;) {
        while (pool.gen == seen && !pool.quit) pthread_cond_wait(&pool.cv, &pool.mu);
        if (pool.quit) break;
        seen = pool.gen;
        PoolJob j = pool.job;
        pthread_mutex_unlock(&pool.mu);
        j.fn(j.arg);
        pthread_mutex_lock(&pool.mu);
        if (--pool.busy == 0) pthread_cond_signal(&pool.done);
    }
    pthread_mutex_unlock(&pool.mu);
    return NULL;
}

static bool pool_ready(void) {
    if (pool.started) return true;
    if (pool.failed) return false;
    pool.failed = true;
    long cores = sysconf(_SC_NPROCESSORS_ONLN);
    const char *nt = getenv("MINIDB_EMBED_THREADS"); /* threads in all, for tests */
    if (nt && atoi(nt) > 0) cores = atoi(nt);
    if (cores < 2) return false;
    const char *env = getenv("MINIDB_EMBED");
    if (env && strcmp(env, "bert_f32_1thread") == 0) return false;
    int want = cores - 1 > HELPERS_MAX ? HELPERS_MAX : (int)cores - 1;
    for (int i = 0; i < want; i++) {
        if (pthread_create(&pool.th[pool.n], NULL, pool_main, (void *)(uintptr_t)pool.gen) != 0) break;
        pool.n++;
    }
    if (pool.n == 0) return false;
    pool.started = true;
    pool.failed = false;
    return true;
}

/* Every helper starts fn(arg); the caller runs its own share, then waits. */
static void pool_post(void (*fn)(void *), void *arg) {
    pthread_mutex_lock(&pool.mu);
    pool.job = (PoolJob){fn, arg};
    pool.busy = pool.n;
    pool.gen++;
    pthread_cond_broadcast(&pool.cv);
    pthread_mutex_unlock(&pool.mu);
}

static void pool_wait(void) {
    pthread_mutex_lock(&pool.mu);
    while (pool.busy > 0) pthread_cond_wait(&pool.done, &pool.mu);
    pthread_mutex_unlock(&pool.mu);
}

void bert_shutdown(void) {
    if (!pool.started) return;
    pthread_mutex_lock(&pool.mu);
    pool.quit = true;
    pthread_cond_broadcast(&pool.cv);
    pthread_mutex_unlock(&pool.mu);
    for (int i = 0; i < pool.n; i++) pthread_join(pool.th[i], NULL);
    pool.n = 0;
    pool.started = false;
    pool.quit = false;
}

/* The outputs of a product in parts (even boundaries: the kernel takes
 * output pairs), taken by the caller and the helpers in turn. */
typedef struct LinJob {
    const float *X, *W, *b;
    float *Y;
    int T, in, out, parts;
    atomic_int next;
} LinJob;

static void lin_run(void *arg) {
    LinJob *j = arg;
    for (;;) {
        int k = atomic_fetch_add(&j->next, 1);
        if (k >= j->parts) break;
        int o0 = (int)(((long long)j->out * k / j->parts) & ~1LL);
        int o1 = k + 1 == j->parts ? j->out : (int)(((long long)j->out * (k + 1) / j->parts) & ~1LL);
        linear_range(j->X, j->T, j->in, j->W, j->b, j->out, o0, o1, j->Y);
    }
}

static void linear(const float *X, int T, int in, const float *W, const float *b, int out, float *Y) {
    if (tl_nosplit || (size_t)T * (size_t)in * (size_t)out < 200000 || out < 16 || !pool_ready()) {
        linear_range(X, T, in, W, b, out, 0, out, Y);
        return;
    }
    LinJob job = {X, W, b, Y, T, in, out, pool.n + 1, 0};
    atomic_init(&job.next, 0);
    pool_post(lin_run, &job);
    lin_run(&job);
    pool_wait();
}

/* method bert_amx: the same product on AMX tiles, the outputs split in
 * blocks of 32 between the caller and the helpers when it is big. */
typedef struct AmxJob {
    const AmxMat *A;
    const uint16_t *Xb;
    const float *b;
    float *Y;
    int T, out, parts;
    atomic_int next;
    const AmxMat *gnext; /* set: GELU'd bf16 into Yb, the input of gnext */
    uint16_t *Yb;
} AmxJob;

static void amx_run(void *arg) {
    AmxJob *j = arg;
    for (;;) {
        int k = atomic_fetch_add(&j->next, 1);
        if (k >= j->parts) break;
        int o0 = (int)(((long long)j->out * k / j->parts) & ~31LL);
        int o1 = k + 1 == j->parts ? j->out : (int)(((long long)j->out * (k + 1) / j->parts) & ~31LL);
        if (j->Yb) amx_linear_gelu(j->A, j->Xb, j->T, j->b, o0, o1, j->gnext, j->Yb);
        else amx_linear(j->A, j->Xb, j->T, j->b, o0, o1, j->Y);
    }
}

/* The product of a prepared bf16 input Xb (amx_act / amx_linear_gelu),
 * split over the helpers when big; with gnext, GELU'd bf16 into Yb. */
static void tiles_run(const AmxMat *A, const uint16_t *Xb, int T, int in, const float *b, int out, float *Y,
                      const AmxMat *gnext, uint16_t *Yb) {
    AmxJob job = {A, Xb, b, Y, T, out, 1, 0, gnext, Yb};
    if (!(tl_nosplit || (size_t)T * (size_t)in * (size_t)out < 4000000 || out < 64 || !pool_ready())) {
        job.parts = pool.n + 1;
    }
    atomic_init(&job.next, 0);
    if (job.parts == 1) {
        amx_run(&job);
        return;
    }
    pool_post(amx_run, &job);
    amx_run(&job);
    pool_wait();
}

/* Y = X·Wᵀ + b on tiles when the layer has them (A), else in f32. */
static void linear_w(const AmxMat *A, const float *X, int T, int in, const float *W, const float *b, int out,
                     float *Y) {
    if (!A) {
        linear(X, T, in, W, b, out, Y);
        return;
    }
    uint16_t *Xb = amx_act(A, X, T);
    tiles_run(A, Xb, T, in, b, out, Y, NULL, NULL);
    free(Xb);
}

/* GELU (erf form): x/2 · (1 + erf(x/√2)). The AVX2 version uses erf ≈
 * 1 − (a1·t + … + a5·t⁵)·e^(−z²), t = 1/(1 + p·z) (Abramowitz–Stegun
 * 7.1.26, |error| ≤ 1.5e-7) with a Cephes-style polynomial e^x; erff
 * itself was about a sixth of all instructions of a forward pass. */
static void gelu_scalar(float *v, size_t n) {
    for (size_t k = 0; k < n; k++) v[k] = 0.5f * v[k] * (1.0f + erff(v[k] * 0.70710678118654752f));
}

#ifdef HAVE_X86
/* e^x for x ≤ 0 (clamped at −87). */
__attribute__((target("avx2,fma"))) static inline __m256 exp_neg_avx2(__m256 x) {
    x = _mm256_max_ps(x, _mm256_set1_ps(-87.0f));
    __m256 fx = _mm256_floor_ps(_mm256_fmadd_ps(x, _mm256_set1_ps(1.44269504088896341f), _mm256_set1_ps(0.5f)));
    x = _mm256_fnmadd_ps(fx, _mm256_set1_ps(0.693359375f), x);
    x = _mm256_fnmadd_ps(fx, _mm256_set1_ps(-2.12194440e-4f), x);
    __m256 y = _mm256_set1_ps(1.9875691500e-4f);
    y = _mm256_fmadd_ps(y, x, _mm256_set1_ps(1.3981999507e-3f));
    y = _mm256_fmadd_ps(y, x, _mm256_set1_ps(8.3334519073e-3f));
    y = _mm256_fmadd_ps(y, x, _mm256_set1_ps(4.1665795894e-2f));
    y = _mm256_fmadd_ps(y, x, _mm256_set1_ps(1.6666665459e-1f));
    y = _mm256_fmadd_ps(y, x, _mm256_set1_ps(5.0000001201e-1f));
    y = _mm256_fmadd_ps(y, _mm256_mul_ps(x, x), _mm256_add_ps(x, _mm256_set1_ps(1.0f)));
    __m256i e = _mm256_slli_epi32(_mm256_add_epi32(_mm256_cvtps_epi32(fx), _mm256_set1_epi32(127)), 23);
    return _mm256_mul_ps(y, _mm256_castsi256_ps(e));
}

__attribute__((target("avx2,fma"))) static void gelu_avx2(float *v, size_t n) {
    const __m256 sign = _mm256_set1_ps(-0.0f), one = _mm256_set1_ps(1.0f), half = _mm256_set1_ps(0.5f);
    size_t k = 0;
    for (; k + 8 <= n; k += 8) {
        __m256 x = _mm256_loadu_ps(v + k);
        __m256 z = _mm256_mul_ps(x, _mm256_set1_ps(0.70710678118654752f));
        __m256 az = _mm256_andnot_ps(sign, z);
        __m256 t = _mm256_div_ps(one, _mm256_fmadd_ps(az, _mm256_set1_ps(0.3275911f), one));
        __m256 p = _mm256_set1_ps(1.061405429f);
        p = _mm256_fmadd_ps(p, t, _mm256_set1_ps(-1.453152027f));
        p = _mm256_fmadd_ps(p, t, _mm256_set1_ps(1.421413741f));
        p = _mm256_fmadd_ps(p, t, _mm256_set1_ps(-0.284496736f));
        p = _mm256_fmadd_ps(p, t, _mm256_set1_ps(0.254829592f));
        p = _mm256_mul_ps(p, t);
        __m256 e = exp_neg_avx2(_mm256_xor_ps(_mm256_mul_ps(az, az), sign));
        __m256 erf_abs = _mm256_fnmadd_ps(p, e, one);
        __m256 erf = _mm256_or_ps(erf_abs, _mm256_and_ps(z, sign));
        _mm256_storeu_ps(v + k, _mm256_mul_ps(_mm256_mul_ps(half, x), _mm256_add_ps(one, erf)));
    }
    gelu_scalar(v + k, n - k);
}
#endif

static void gelu(float *v, size_t n) {
#ifdef HAVE_X86
    if (use_avx2 && !libm_gelu) {
        gelu_avx2(v, n);
        return;
    }
#endif
    gelu_scalar(v, n);
}

#ifdef HAVE_X86
/* The same sums in 8 double lanes (the scalar loop waits on each add). */
__attribute__((target("avx2,fma"))) static void layernorm_avx2(float *x, int n, const float *w, const float *b,
                                                              float eps) {
    __m256d s0 = _mm256_setzero_pd(), s1 = s0;
    int i = 0;
    for (; i + 8 <= n; i += 8) {
        __m256 v = _mm256_loadu_ps(x + i);
        s0 = _mm256_add_pd(s0, _mm256_cvtps_pd(_mm256_castps256_ps128(v)));
        s1 = _mm256_add_pd(s1, _mm256_cvtps_pd(_mm256_extractf128_ps(v, 1)));
    }
    double t[4];
    _mm256_storeu_pd(t, _mm256_add_pd(s0, s1));
    double mean = t[0] + t[1] + t[2] + t[3];
    for (int j = i; j < n; j++) mean += x[j];
    mean /= n;
    __m256d m = _mm256_set1_pd(mean);
    s0 = _mm256_setzero_pd();
    s1 = s0;
    for (i = 0; i + 8 <= n; i += 8) {
        __m256 v = _mm256_loadu_ps(x + i);
        __m256d d0 = _mm256_sub_pd(_mm256_cvtps_pd(_mm256_castps256_ps128(v)), m);
        __m256d d1 = _mm256_sub_pd(_mm256_cvtps_pd(_mm256_extractf128_ps(v, 1)), m);
        s0 = _mm256_fmadd_pd(d0, d0, s0);
        s1 = _mm256_fmadd_pd(d1, d1, s1);
    }
    _mm256_storeu_pd(t, _mm256_add_pd(s0, s1));
    double var = t[0] + t[1] + t[2] + t[3];
    for (int j = i; j < n; j++) var += (x[j] - mean) * (x[j] - mean);
    var /= n;
    float inv = (float)(1.0 / sqrt(var + eps)), fm = (float)mean;
    __m256 vi = _mm256_set1_ps(inv), vm = _mm256_set1_ps(fm);
    for (i = 0; i + 8 <= n; i += 8) {
        __m256 y = _mm256_mul_ps(_mm256_sub_ps(_mm256_loadu_ps(x + i), vm), vi);
        _mm256_storeu_ps(x + i, _mm256_fmadd_ps(y, _mm256_loadu_ps(w + i), _mm256_loadu_ps(b + i)));
    }
    for (; i < n; i++) x[i] = (float)((x[i] - mean) * inv) * w[i] + b[i];
}
#endif

static void layernorm(float *x, int n, const float *w, const float *b, float eps) {
#ifdef HAVE_X86
    if (use_avx2) {
        layernorm_avx2(x, n, w, b, eps);
        return;
    }
#endif
    double mean = 0, var = 0;
    for (int i = 0; i < n; i++) mean += x[i];
    mean /= n;
    for (int i = 0; i < n; i++) var += (x[i] - mean) * (x[i] - mean);
    var /= n;
    float inv = (float)(1.0 / sqrt(var + eps));
    for (int i = 0; i < n; i++) x[i] = (float)((x[i] - mean) * inv) * w[i] + b[i];
}

/* F32 tensors are read in place from the mapping (little-endian host,
 * float-aligned data; MINIDB_EMBED_COPY=1 copies them anyway); other
 * types are converted into owned f32 copies. */
static const float *tensor(Bert *m, const SafeTensors *st, const char *name, int64_t count, char *err,
                           size_t errlen, const float **slot) {
    const StTensor *t = st_find(st, name);
    if (!t) { /* weights saved from a BertModel inside another model */
        char full[256];
        snprintf(full, sizeof full, "bert.%s", name);
        t = st_find(st, full);
    }
    if (!t || t->count != count) {
        snprintf(err, errlen, "model.safetensors: tensor %s is missing or has the wrong size", name);
        return NULL;
    }
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    static int copy = -1;
    if (copy < 0) copy = getenv("MINIDB_EMBED_COPY") != NULL;
    if (!copy && t->dtype == ST_F32 && (uintptr_t)t->data % _Alignof(float) == 0) {
        m->mapped = true;
        vec_push(&m->slots, slot);
        vec_push(&m->counts, (size_t)count);
        return (const float *)(const void *)t->data;
    }
#endif
    float *f = xmalloc((size_t)count * sizeof(float));
    vec_push(&m->owned, f);
    if (!st_to_f32(t, f)) {
        snprintf(err, errlen, "model.safetensors: tensor %s has an unsupported type", name);
        return NULL;
    }
    return f;
}

static bool load_layer(Bert *m, const SafeTensors *st, int l, char *err, size_t errlen) {
    BertLayer *L = &m->L[l];
    int64_t H = m->hidden, I = m->inter;
    char n[128];
#define T(field, suffix, count) \
    snprintf(n, sizeof n, "encoder.layer.%d.%s", l, suffix); \
    if (!(L->field = tensor(m, st, n, count, err, errlen, &L->field))) return false;
    T(qw, "attention.self.query.weight", H * H) T(qb, "attention.self.query.bias", H)
    T(kw, "attention.self.key.weight", H * H) T(kb, "attention.self.key.bias", H)
    T(vw, "attention.self.value.weight", H * H) T(vb, "attention.self.value.bias", H)
    T(ow, "attention.output.dense.weight", H * H) T(ob, "attention.output.dense.bias", H)
    T(ln1w, "attention.output.LayerNorm.weight", H) T(ln1b, "attention.output.LayerNorm.bias", H)
    T(iw, "intermediate.dense.weight", I * H) T(ib, "intermediate.dense.bias", I)
    T(o2w, "output.dense.weight", H * I) T(o2b, "output.dense.bias", H)
    T(ln2w, "output.LayerNorm.weight", H) T(ln2b, "output.LayerNorm.bias", H)
#undef T
    return true;
}

/* method bert_amx: the layers' weights as tiles, packed on all cores. */
typedef struct PackJob {
    Bert *m;
    atomic_int next;
} PackJob;

static void pack_run(void *arg) {
    PackJob *j = arg;
    int H = j->m->hidden, I = j->m->inter;
    for (;;) {
        int l = atomic_fetch_add(&j->next, 1);
        if (l >= j->m->layers) break;
        BertLayer *L = &j->m->L[l];
        L->qa = amx_pack(L->qw, H, H);
        L->ka = amx_pack(L->kw, H, H);
        L->va = amx_pack(L->vw, H, H);
        L->oa = amx_pack(L->ow, H, H);
        L->ia = amx_pack(L->iw, I, H);
        L->o2a = amx_pack(L->o2w, H, I);
    }
}

Bert *bert_load(const char *dir, const JNode *config, BertPooling pooling, char *err, size_t errlen) {
    if (!dot) pick_dot();
    Bert *m = xcalloc(1, sizeof *m);
    m->layers = (int)json_num(config, "num_hidden_layers", 0);
    m->heads = (int)json_num(config, "num_attention_heads", 0);
    m->hidden = (int)json_num(config, "hidden_size", 0);
    m->inter = (int)json_num(config, "intermediate_size", 0);
    m->maxpos = (int)json_num(config, "max_position_embeddings", 512);
    m->ntypes = (int)json_num(config, "type_vocab_size", 2);
    m->vocab = (int)json_num(config, "vocab_size", 0);
    m->eps = (float)json_num(config, "layer_norm_eps", 1e-12);
    m->pooling = pooling;
    const char *act = json_str(config, "hidden_act", "gelu");
    if (m->layers <= 0 || m->layers > 64 || m->heads <= 0 || m->hidden <= 0 || m->hidden % m->heads ||
        m->inter <= 0 || m->vocab <= 0 || m->maxpos <= 0 || m->ntypes <= 0 || strcmp(act, "gelu") != 0) {
        snprintf(err, errlen, "config.json: unsupported BERT configuration");
        free(m);
        return NULL;
    }
    char path[PATH_MAX];
    int pn = snprintf(path, sizeof path, "%s/model.safetensors", dir);
    SafeTensors st;
    if (pn < 0 || (size_t)pn >= sizeof path || !st_open(&st, path, err, errlen)) {
        free(m);
        return NULL;
    }
    int64_t H = m->hidden;
    m->L = xcalloc((size_t)m->layers, sizeof *m->L);
    bool ok = (m->wemb = tensor(m, &st, "embeddings.word_embeddings.weight", m->vocab * H, err, errlen, &m->wemb)) &&
              (m->pemb = tensor(m, &st, "embeddings.position_embeddings.weight", m->maxpos * H, err, errlen, &m->pemb)) &&
              (m->temb = tensor(m, &st, "embeddings.token_type_embeddings.weight", m->ntypes * H, err, errlen, &m->temb)) &&
              (m->elnw = tensor(m, &st, "embeddings.LayerNorm.weight", H, err, errlen, &m->elnw)) &&
              (m->elnb = tensor(m, &st, "embeddings.LayerNorm.bias", H, err, errlen, &m->elnb));
    for (int l = 0; ok && l < m->layers; l++) ok = load_layer(m, &st, l, err, errlen);
    if (ok && strcmp(default_method("embed"), "bert_amx") == 0 && amx_ready()) {
        PackJob job = {.m = m};
        atomic_init(&job.next, 0);
        if (!tl_nosplit && pool_ready()) {
            pool_post(pack_run, &job);
            pack_run(&job);
            pool_wait();
        } else {
            pack_run(&job);
        }
    }
    if (m->mapped) m->st = st; /* weights point into the mapping: bert_free unmaps */
    else st_close(&st);
    if (!ok) {
        bert_free(m);
        return NULL;
    }
    return m;
}

/* Batches copy the weights out of the mapping once: in this run's
 * benchmark the mapped weights made 200 texts slower (5.5 → 7.0 s, noisy
 * machine) while a single first embed() is 3× faster without the copy. */
static void own_weights(Bert *m) {
    if (!m->mapped) return;
    for (size_t i = 0; i < m->slots.len; i++) {
        float *f = xmalloc(m->counts.items[i] * sizeof(float));
        memcpy(f, *m->slots.items[i], m->counts.items[i] * sizeof(float));
        *m->slots.items[i] = f;
        vec_push(&m->owned, f);
    }
    st_close(&m->st);
    m->mapped = false;
}

void bert_free(Bert *m) {
    if (!m) return;
    if (m->mapped) st_close(&m->st);
    vec_free(&m->slots);
    vec_free(&m->counts);
    for (size_t i = 0; i < m->owned.len; i++) free(m->owned.items[i]);
    vec_free(&m->owned);
    for (int l = 0; m->L && l < m->layers; l++) {
        BertLayer *L = &m->L[l];
        amx_free(L->qa);
        amx_free(L->ka);
        amx_free(L->va);
        amx_free(L->oa);
        amx_free(L->ia);
        amx_free(L->o2a);
    }
    free(m->L);
    free(m);
}

int bert_hidden(const Bert *m) { return m->hidden; }
int bert_max_positions(const Bert *m) { return m->maxpos; }

/* Self-attention of one text's T rows (Q, K, V already computed). */
static void attention(const Bert *m, const BertLayer *L, const float *Q, const float *K, const float *V, int T,
                      float *ctx, float *scores) {
    int H = m->hidden, dh = H / m->heads;
    if (L->qa && amx_has_tiles()) {
        amx_attention(Q, K, V, T, H, m->heads, ctx);
        return;
    }
    float scale = 1.0f / sqrtf((float)dh);
    for (int h = 0; h < m->heads; h++) {
        for (int i = 0; i < T; i++) {
            const float *q = Q + (size_t)i * (size_t)H + (size_t)h * (size_t)dh;
            float mx = -INFINITY;
            for (int j = 0; j < T; j++) {
                scores[j] = dot(q, K + (size_t)j * (size_t)H + (size_t)h * (size_t)dh, dh) * scale;
                if (scores[j] > mx) mx = scores[j];
            }
            float sum = 0;
            for (int j = 0; j < T; j++) {
                scores[j] = expf(scores[j] - mx);
                sum += scores[j];
            }
            float *c = ctx + (size_t)i * (size_t)H + (size_t)h * (size_t)dh;
            memset(c, 0, sizeof(float) * (size_t)dh);
            float inv = 1.0f / sum;
            for (int j = 0; j < T; j++) axpy(c, V + (size_t)j * (size_t)H + (size_t)h * (size_t)dh, scores[j] * inv, dh);
        }
    }
}

/* nb texts in one pass: their rows follow each other, so every product
 * sees one matrix of all rows (bigger products: each weight tile read
 * once for all texts, row padding once per batch); positions, attention
 * and pooling stay per text. Rows are independent in every product, so
 * a text's vector is the same alone or in a batch. */
static void forward(const Bert *m, const int32_t *const *ids, const int *lens, int nb, float *outs) {
    int H = m->hidden, I = m->inter, T = 0, maxT = 0;
    for (int b = 0; b < nb; b++) {
        T += lens[b];
        if (lens[b] > maxT) maxT = lens[b];
    }
    if (T <= 0) {
        for (int b = 0; b < nb; b++) memset(outs + (size_t)b * (size_t)H, 0, sizeof(float) * (size_t)H);
        return;
    }
    size_t th = (size_t)T * (size_t)H;
    /* cache-line aligned: the tile write-back stores whole lines of rows */
    float *X = xaligned(sizeof(float) * th, 0), *Q = xaligned(sizeof(float) * th, 0);
    float *K = xaligned(sizeof(float) * th, 0), *V = xaligned(sizeof(float) * th, 0);
    float *C = xaligned(sizeof(float) * th, 0), *inter = NULL, *scores = xmalloc(sizeof(float) * (size_t)maxT);
    for (int b = 0, r = 0; b < nb; b++) {
        for (int t = 0; t < lens[b]; t++, r++) {
            int id = ids[b][t] >= 0 && ids[b][t] < m->vocab ? ids[b][t] : 0;
            float *x = X + (size_t)r * (size_t)H;
            for (int d = 0; d < H; d++) {
                x[d] = m->wemb[(size_t)id * (size_t)H + (size_t)d] + m->pemb[(size_t)t * (size_t)H + (size_t)d] +
                       m->temb[d];
            }
            layernorm(x, H, m->elnw, m->elnb, m->eps);
        }
    }
    for (int l = 0; l < m->layers; l++) {
        const BertLayer *L = &m->L[l];
        linear_w(L->qa, X, T, H, L->qw, L->qb, H, Q);
        linear_w(L->ka, X, T, H, L->kw, L->kb, H, K);
        linear_w(L->va, X, T, H, L->vw, L->vb, H, V);
        for (int b = 0, r = 0; b < nb; r += lens[b++]) {
            size_t off = (size_t)r * (size_t)H;
            attention(m, L, Q + off, K + off, V + off, lens[b], C + off, scores);
        }
        linear_w(L->oa, C, T, H, L->ow, L->ob, H, Q); /* Q reused as the attention output */
        for (int t = 0; t < T; t++) {
            float *x = X + (size_t)t * (size_t)H, *a = Q + (size_t)t * (size_t)H;
            for (int d = 0; d < H; d++) x[d] += a[d];
            layernorm(x, H, L->ln1w, L->ln1b, m->eps);
        }
        if (L->ia && L->o2a && !libm_gelu) { /* tiles: GELU and bf16 in the first product's write-back */
            uint16_t *Xb = amx_act(L->ia, X, T), *Gb = amx_act_zero(L->o2a, T);
            tiles_run(L->ia, Xb, T, H, L->ib, I, NULL, L->o2a, Gb);
            tiles_run(L->o2a, Gb, T, I, L->o2b, H, Q, NULL, NULL);
            free(Xb);
            free(Gb);
        } else {
            if (!inter) inter = xaligned(sizeof(float) * (size_t)T * (size_t)I, 0);
            linear_w(L->ia, X, T, H, L->iw, L->ib, I, inter);
            gelu(inter, (size_t)T * (size_t)I);
            linear_w(L->o2a, inter, T, I, L->o2w, L->o2b, H, Q);
        }
        for (int t = 0; t < T; t++) {
            float *x = X + (size_t)t * (size_t)H, *a = Q + (size_t)t * (size_t)H;
            for (int d = 0; d < H; d++) x[d] += a[d];
            layernorm(x, H, L->ln2w, L->ln2b, m->eps);
        }
    }
    for (int b = 0, r = 0; b < nb; r += lens[b++]) {
        const float *Xs = X + (size_t)r * (size_t)H;
        int n = lens[b];
        float *out = outs + (size_t)b * (size_t)H;
        for (int d = 0; d < H; d++) {
            double acc = m->pooling == POOL_MAX ? -INFINITY : 0;
            for (int t = 0; t < (m->pooling == POOL_CLS ? (n > 0) : n); t++) {
                double v = Xs[(size_t)t * (size_t)H + (size_t)d];
                acc = m->pooling == POOL_MAX ? (v > acc ? v : acc) : acc + v;
            }
            out[d] = (float)(n == 0 ? 0 : m->pooling == POOL_MEAN ? acc / n : acc);
        }
    }
    free(X);
    free(Q);
    free(K);
    free(V);
    free(C);
    free(inter);
    free(scores);
}

void bert_embed(const Bert *m, const int32_t *ids, int T, float *out) { forward(m, &ids, &T, 1, out); }

/* Rows per batch: texts are added to a batch until it has this many rows
 * (MINIDB_EMBED_BATCH_ROWS; 0 or 1: one text per pass). */
static int batch_rows(void) {
    static int rows = -1;
    if (rows < 0) {
        const char *e = getenv("MINIDB_EMBED_BATCH_ROWS");
        rows = e ? atoi(e) : 512;
        if (rows < 0) rows = 0;
    }
    return rows;
}

/* Batches of texts are taken from a shared counter by the main thread
 * and the helper, each running whole forward passes without splitting. */
typedef struct ManyJob {
    const Bert *m;
    const int32_t *const *ids;
    const int *lens;
    int n, threads;
    float *outs;
    atomic_int next;
} ManyJob;

static void many_run(void *arg) {
    ManyJob *j = arg;
    int budget = batch_rows();
    for (;;) {
        int i = atomic_load(&j->next), e;
        do {
            if (i >= j->n) return;
            /* at most a 2·threads-th of what is left, so the threads end
             * together (guided scheduling) */
            int most = (j->n - i) / (2 * j->threads), rows = 0;
            e = i;
            while (e < j->n && (e == i || (e - i < most && rows + j->lens[e] <= budget))) rows += j->lens[e++];
        } while (!atomic_compare_exchange_weak(&j->next, &i, e));
        forward(j->m, j->ids + i, j->lens + i, e - i, j->outs + (size_t)i * (size_t)j->m->hidden);
    }
}

void bert_embed_many(Bert *m, const int32_t *const *ids, const int *lens, int n, float *outs) {
    if (n >= 2 && !(m->layers && m->L[0].qa)) own_weights(m); /* (tiles: the f32 products are not read) */
    ManyJob job = {.m = m, .ids = ids, .lens = lens, .n = n, .threads = 1, .outs = outs};
    atomic_init(&job.next, 0);
    if (n < 2 || tl_nosplit || !pool_ready()) {
        many_run(&job);
        return;
    }
    job.threads = pool.n + 1;
    pool_post(many_run, &job);
    tl_nosplit = true;
    many_run(&job);
    tl_nosplit = false;
    pool_wait();
}
