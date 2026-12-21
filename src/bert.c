/* BERT encoder forward pass: see bert.h. One text or a batch of texts
 * per pass (their rows stacked), products on AMX tiles in 8 bits
 * (bert_amx8) or bf16 (bert_amx), or in f32 with an AVX2+FMA dot product
 * when the processor has it. */
#include "bert.h"
#include "threads.h"

#include <limits.h>
#include <math.h>
#include <pthread.h>
#include <time.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "amx.h"
#include "amx8.h"
#include "bert_ops.h"
#include "methods.h"
#include "safetensors.h"
#include "util.h"

#if defined(__x86_64__) || defined(__i386__)
#include <immintrin.h>
#define HAVE_X86 1
#endif

typedef struct BertLayer {
    const float *qw, *qb, *kw, *kb, *vw, *vb, *ow, *ob, *ln1w, *ln1b, *iw, *ib, *o2w, *o2b, *ln2w, *ln2b;
    AmxMat *qa, *ka, *va, *oa, *ia, *o2a;  /* method bert_amx: the weights as bf16 tiles (owned) */
    Amx8Mat *q8, *k8, *v8, *o8, *i8, *o28; /* method bert_amx8: as 8-bit tiles (owned) */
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

static struct {
    pthread_t *th;         /* threads_max() - 1 helpers at most (MINIDB_THREADS) */
    int n;                 /* helpers running */
    pthread_mutex_t mu;
    pthread_cond_t cv, done;
    unsigned gen;          /* job number: helpers run each new one once */
    int inside;            /* helpers running the posted job now */
    bool quit, started, failed;
    PoolJob job;           /* fn NULL once closed by pool_wait */
} pool = {.mu = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER, .done = PTHREAD_COND_INITIALIZER};

static _Thread_local bool tl_nosplit;

/* Waiting spins this long before sleeping on the condition variable: the
 * products of one forward pass come every few to some tens of
 * microseconds, and waking a sleeping thread costs about as much, so a
 * split product would gain nothing (2026-12-19). pool.gen, pool.inside
 * and pool.quit are written under pool.mu and read with atomic loads.
 * Every job hands out its parts from a shared counter, so the caller can
 * do them all: pool_wait closes the job and waits only for helpers that
 * entered it. (Waiting for every helper cost 8x per embed() when another
 * process held one of the 2 cores: the descheduled helper had to wake up
 * just to see there was nothing left.) */
enum { SPIN_NS = 100000 };

static long long now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static inline void cpu_relax(void) {
#if defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#endif
}

/* Spins until done() or SPIN_NS pass; true if done. */
static bool spin_until(bool (*done)(unsigned), unsigned arg) {
    long long end = 0;
    for (unsigned i = 0;; i++) {
        if (done(arg)) return true;
        if ((i & 255) == 0) {
            long long t = now_ns();
            if (!end) end = t + SPIN_NS;
            else if (t > end) return false;
        }
        cpu_relax();
    }
}

static bool new_job(unsigned seen) {
    return __atomic_load_n(&pool.gen, __ATOMIC_ACQUIRE) != seen || __atomic_load_n(&pool.quit, __ATOMIC_ACQUIRE);
}

static bool none_inside(unsigned unused) {
    (void)unused;
    return __atomic_load_n(&pool.inside, __ATOMIC_ACQUIRE) == 0;
}

static void *pool_main(void *arg) {
    /* the job number when the helper was created: a job posted before it
     * got here is still new to it */
    unsigned seen = (unsigned)(uintptr_t)arg;
    tl_nosplit = true;
    for (;;) {
        spin_until(new_job, seen);
        pthread_mutex_lock(&pool.mu);
        while (!new_job(seen)) pthread_cond_wait(&pool.cv, &pool.mu);
        if (pool.quit) {
            pthread_mutex_unlock(&pool.mu);
            break;
        }
        seen = pool.gen;
        PoolJob j = pool.job;
        if (!j.fn) { /* closed before this helper got here */
            pthread_mutex_unlock(&pool.mu);
            continue;
        }
        __atomic_add_fetch(&pool.inside, 1, __ATOMIC_ACQ_REL);
        pthread_mutex_unlock(&pool.mu);
        j.fn(j.arg);
        pthread_mutex_lock(&pool.mu);
        if (__atomic_sub_fetch(&pool.inside, 1, __ATOMIC_ACQ_REL) == 0) pthread_cond_signal(&pool.done);
        pthread_mutex_unlock(&pool.mu);
    }
    return NULL;
}

static bool pool_ready(void) {
    if (pool.started) return true;
    if (pool.failed) return false;
    pool.failed = true;
    int cores = threads_max();
    const char *nt = getenv("MINIDB_EMBED_THREADS"); /* threads in all, for tests */
    if (nt && atoi(nt) > 0) cores = atoi(nt);
    if (getenv("MINIDB_THREADS") && cores > threads_max()) cores = threads_max(); /* (the whole program's limit) */
    if (cores < 2) return false;
    const char *env = getenv("MINIDB_EMBED");
    if (env && strcmp(env, "bert_f32_1thread") == 0) return false;
    int want = cores - 1;
    if (!pool.th) pool.th = xmalloc(sizeof *pool.th * (size_t)want);
    for (int i = 0; i < want; i++) {
        if (pthread_create(&pool.th[pool.n], NULL, pool_main, (void *)(uintptr_t)pool.gen) != 0) break;
        pool.n++;
    }
    if (pool.n == 0) return false;
    pool.started = true;
    pool.failed = false;
    return true;
}

/* Helpers that get to it run fn(arg); the caller runs fn(arg) too (it
 * takes whatever parts are left), then pool_wait. */
static void pool_post(void (*fn)(void *), void *arg) {
    pthread_mutex_lock(&pool.mu);
    pool.job = (PoolJob){fn, arg};
    __atomic_store_n(&pool.gen, pool.gen + 1, __ATOMIC_RELEASE);
    pthread_cond_broadcast(&pool.cv);
    pthread_mutex_unlock(&pool.mu);
}

/* Closes the posted job (no helper enters it any more) and waits for
 * the helpers inside it: after this the job may go out of scope. */
static void pool_wait(void) {
    pthread_mutex_lock(&pool.mu);
    pool.job.fn = NULL;
    pthread_mutex_unlock(&pool.mu);
    if (spin_until(none_inside, 0)) return;
    pthread_mutex_lock(&pool.mu);
    while (!none_inside(0)) pthread_cond_wait(&pool.done, &pool.mu);
    pthread_mutex_unlock(&pool.mu);
}

void bert_shutdown(void) {
    if (!pool.started) return;
    pthread_mutex_lock(&pool.mu);
    __atomic_store_n(&pool.quit, true, __ATOMIC_RELEASE);
    pthread_cond_broadcast(&pool.cv);
    pthread_mutex_unlock(&pool.mu);
    for (int i = 0; i < pool.n; i++) pthread_join(pool.th[i], NULL);
    free(pool.th);
    pool.th = NULL;
    pool.n = 0;
    pool.started = false;
    __atomic_store_n(&pool.quit, false, __ATOMIC_RELEASE);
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
        bert_linear_range(j->X, j->T, j->in, j->W, j->b, j->out, o0, o1, j->Y);
    }
}

static void linear(const float *X, int T, int in, const float *W, const float *b, int out, float *Y) {
    if (tl_nosplit || (size_t)T * (size_t)in * (size_t)out < 200000 || out < 16 || !pool_ready()) {
        bert_linear_range(X, T, in, W, b, out, 0, out, Y);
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
    if (!(tl_nosplit || (size_t)T * (size_t)in * (size_t)out < 500000 || out < 64 || !pool_ready())) {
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

/* Method bert_amx8: up to 3 products of the same input, each with its
 * outputs in parts as above. */
typedef struct Prod8 {
    const Amx8Mat *A;
    const float *b;
    float *Y;
} Prod8;

typedef struct Amx8Job {
    const Prod8 *p;
    const Act8 *X;
    int np, out, parts;
    bool gelu;
    atomic_int next;
} Amx8Job;

static void amx8_run(void *arg) {
    Amx8Job *j = arg;
    for (;;) {
        int k = atomic_fetch_add(&j->next, 1);
        if (k >= j->np * j->parts) break;
        const Prod8 *p = &j->p[k / j->parts];
        k %= j->parts;
        int o0 = (int)(((long long)j->out * k / j->parts) & ~31LL);
        int o1 = k + 1 == j->parts ? j->out : (int)(((long long)j->out * (k + 1) / j->parts) & ~31LL);
        amx8_linear(p->A, j->X, p->b, o0, o1, j->gelu, p->Y);
    }
}

/* The products p[0 … np) of the T × in floats X, cut off at limit × the
 * mean size of a row (amx8.h). */
static void linear8(const Prod8 *p, int np, const float *X, int T, int in, float limit, int out, bool gelu) {
    Act8 *a = amx8_act(X, T, in, limit);
    Amx8Job job = {p, a, np, out, 1, gelu, 0};
    atomic_init(&job.next, 0);
    if (tl_nosplit || (size_t)T * (size_t)in * (size_t)out * (size_t)np < 500000 || out < 64 || !pool_ready()) {
        amx8_run(&job);
    } else {
        job.parts = np == 1 ? pool.n + 1 : (pool.n + np) / np; /* np products give parts by themselves */
        pool_post(amx8_run, &job);
        amx8_run(&job);
        pool_wait();
    }
    act8_free(a);
}

/* Where the inputs of the products are cut off (times the mean size of
 * a row's numbers): inputs of attention and of the first feed-forward
 * product; GELU'd inputs, most of them near 0. Measured on 58 texts of
 * the bundled models: at worst 0.9975 cosine to the f32 vectors, with
 * about one number per row cut off (EXPERIMENTS.md). */
static const float CUT = 8, CUT_GELU = 15;

/* The feed-forward part, a few rows at a time: the numbers between its
 * two products (4 × as wide) stay in the cache. */
static void feed_forward8(const BertLayer *L, const float *X, int T, int H, int I, float *inter, float *Y) {
    enum { ROWS = 64 };
    for (int t = 0; t < T; t += ROWS) {
        const int n = T - t < ROWS ? T - t : ROWS;
        linear8(&(Prod8){L->i8, L->ib, inter}, 1, X + (size_t)t * (size_t)H, n, H, CUT, I, true);
        linear8(&(Prod8){L->o28, L->o2b, Y + (size_t)t * (size_t)H}, 1, inter, n, I, CUT_GELU, H, false);
    }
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
    static _Thread_local int copy = -1;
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

/* methods bert_amx8 and bert_amx: the layers' weights as tiles, packed on
 * all cores. */
typedef struct PackJob {
    Bert *m;
    bool bytes; /* 8 bits, else bf16 */
    atomic_int next;
} PackJob;

static void pack_run(void *arg) {
    PackJob *j = arg;
    int H = j->m->hidden, I = j->m->inter;
    for (;;) {
        int l = atomic_fetch_add(&j->next, 1);
        if (l >= j->m->layers) break;
        BertLayer *L = &j->m->L[l];
        if (j->bytes) {
            L->q8 = amx8_pack(L->qw, H, H);
            L->k8 = amx8_pack(L->kw, H, H);
            L->v8 = amx8_pack(L->vw, H, H);
            L->o8 = amx8_pack(L->ow, H, H);
            L->i8 = amx8_pack(L->iw, I, H);
            L->o28 = amx8_pack(L->o2w, H, I);
            continue;
        }
        L->qa = amx_pack(L->qw, H, H);
        L->ka = amx_pack(L->kw, H, H);
        L->va = amx_pack(L->vw, H, H);
        L->oa = amx_pack(L->ow, H, H);
        L->ia = amx_pack(L->iw, I, H);
        L->o2a = amx_pack(L->o2w, H, I);
    }
}

Bert *bert_load(const char *dir, const JNode *config, BertPooling pooling, char *err, size_t errlen) {
    bert_ops_init();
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
    const bool bytes = strcmp(default_method("embed"), "bert_amx8") == 0;
    if (ok && (bytes || strcmp(default_method("embed"), "bert_amx") == 0) && amx_ready()) {
        PackJob job = {.m = m, .bytes = bytes && amx8_ready()};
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
        amx8_free(L->q8);
        amx8_free(L->k8);
        amx8_free(L->v8);
        amx8_free(L->o8);
        amx8_free(L->i8);
        amx8_free(L->o28);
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
    if ((L->qa || L->q8) && amx_has_tiles()) {
        amx_attention(Q, K, V, T, H, m->heads, ctx);
        return;
    }
    float scale = 1.0f / sqrtf((float)dh);
    for (int h = 0; h < m->heads; h++) {
        for (int i = 0; i < T; i++) {
            const float *q = Q + (size_t)i * (size_t)H + (size_t)h * (size_t)dh;
            float mx = -INFINITY;
            for (int j = 0; j < T; j++) {
                scores[j] = bert_dot(q, K + (size_t)j * (size_t)H + (size_t)h * (size_t)dh, dh) * scale;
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
            for (int j = 0; j < T; j++) bert_axpy(c, V + (size_t)j * (size_t)H + (size_t)h * (size_t)dh, scores[j] * inv, dh);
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
            bert_layernorm(x, H, m->elnw, m->elnb, m->eps);
        }
    }
    for (int l = 0; l < m->layers; l++) {
        const BertLayer *L = &m->L[l];
        if (L->q8) {
            linear8((Prod8[]){{L->q8, L->qb, Q}, {L->k8, L->kb, K}, {L->v8, L->vb, V}}, 3, X, T, H, CUT, H, false);
        } else {
            linear_w(L->qa, X, T, H, L->qw, L->qb, H, Q);
            linear_w(L->ka, X, T, H, L->kw, L->kb, H, K);
            linear_w(L->va, X, T, H, L->vw, L->vb, H, V);
        }
        for (int b = 0, r = 0; b < nb; r += lens[b++]) {
            size_t off = (size_t)r * (size_t)H;
            attention(m, L, Q + off, K + off, V + off, lens[b], C + off, scores);
        }
        /* Q reused as the attention output */
        if (L->o8) linear8(&(Prod8){L->o8, L->ob, Q}, 1, C, T, H, CUT, H, false);
        else linear_w(L->oa, C, T, H, L->ow, L->ob, H, Q);
        for (int t = 0; t < T; t++) {
            bert_add_layernorm(X + (size_t)t * (size_t)H, Q + (size_t)t * (size_t)H, H, L->ln1w, L->ln1b, m->eps);
        }
        if (L->i8) {
            if (!inter) inter = xaligned(sizeof(float) * (size_t)(T < 64 ? T : 64) * (size_t)I, 0);
            feed_forward8(L, X, T, H, I, inter, Q);
        } else if (L->ia && L->o2a && !bert_ops_libm_gelu()) { /* tiles: GELU and bf16 in the first product's write-back */
            uint16_t *Xb = amx_act(L->ia, X, T), *Gb = amx_act_zero(L->o2a, T);
            tiles_run(L->ia, Xb, T, H, L->ib, I, NULL, L->o2a, Gb);
            tiles_run(L->o2a, Gb, T, I, L->o2b, H, Q, NULL, NULL);
            free(Xb);
            free(Gb);
        } else {
            if (!inter) inter = xaligned(sizeof(float) * (size_t)T * (size_t)I, 0);
            linear_w(L->ia, X, T, H, L->iw, L->ib, I, inter);
            bert_gelu(inter, (size_t)T * (size_t)I);
            linear_w(L->o2a, inter, T, I, L->o2w, L->o2b, H, Q);
        }
        for (int t = 0; t < T; t++) {
            bert_add_layernorm(X + (size_t)t * (size_t)H, Q + (size_t)t * (size_t)H, H, L->ln2w, L->ln2b, m->eps);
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
    static _Thread_local int rows = -1;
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
    if (n >= 2 && !(m->layers && (m->L[0].qa || m->L[0].q8))) own_weights(m); /* (tiles: the f32 products are not read) */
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
