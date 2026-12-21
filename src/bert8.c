/* One encoder layer in 8 bits (embed method bert_amx8): see bert_int.h and
 * amx8.h. The rows of a batch pass in groups that fit the second-level
 * cache together with the weights they meet: whole texts up to ATT_ROWS
 * rows for attention, FF_ROWS rows for the feed-forward part, whose
 * numbers in between are 4 × as wide. */
#include "bert_int.h"

#include <stdatomic.h>
#include <stdlib.h>

#include "bert_ops.h"
#include "bert_pool.h"

enum { ATT_ROWS = 128, FF_ROWS = 64 };

struct Work8 {
    float *Q, *K, *V, *C; /* rows of a group; Q also takes the results of the last product of a part */
    Act8 *x, *mid;        /* inputs of products; GELU'd ones */
};

void work8_free(Work8 *w) {
    if (!w) return;
    free(w->Q);
    free(w->K);
    free(w->V);
    free(w->C);
    act8_free(w->x);
    act8_free(w->mid);
    free(w);
}

static Work8 *work8_make(const Bert *m, const int *lens, int nb, int rows) {
    Work8 *w = xcalloc(1, sizeof *w);
    int most = ATT_ROWS;
    for (int b = 0; b < nb; b++) most = lens[b] > most ? lens[b] : most;
    most = rows < most ? rows : most;
    const size_t size = sizeof(float) * (size_t)most * (size_t)m->hidden;
    /* cache-line aligned: products store whole lines */
    w->Q = xaligned(size, 0);
    w->K = xaligned(size, 0);
    w->V = xaligned(size, 0);
    w->C = xaligned(size, 0);
    w->x = act8_make(most, m->hidden, false);
    w->mid = act8_make(rows < FF_ROWS ? rows : FF_ROWS, m->inter, true);
    return w;
}

/* Up to 3 products of the same input, each with its outputs in parts. */
typedef struct Prod8 {
    const Amx8Mat *A;
    const float *b;
    float *Y;
} Prod8;

typedef struct Amx8Job {
    const Prod8 *p;
    const Act8 *X;
    Act8 *next; /* set: GELU'd into it instead of p's Y */
    int np, out, parts;
    atomic_int k;
} Amx8Job;

static void amx8_run(void *arg) {
    Amx8Job *j = arg;
    for (;;) {
        int k = atomic_fetch_add(&j->k, 1);
        if (k >= j->np * j->parts) break;
        const Prod8 *p = &j->p[k / j->parts];
        k %= j->parts;
        int o0 = (int)(((long long)j->out * k / j->parts) & ~31LL);
        int o1 = k + 1 == j->parts ? j->out : (int)(((long long)j->out * (k + 1) / j->parts) & ~31LL);
        if (j->next) amx8_linear_gelu(p->A, j->X, p->b, o0, o1, j->next);
        else amx8_linear(p->A, j->X, p->b, o0, o1, p->Y);
    }
}

/* The products p[0 … np) of the T × in inputs X. */
static void linear8(const Prod8 *p, int np, const Act8 *X, int T, int in, int out, Act8 *next) {
    Amx8Job job = {p, X, next, np, out, 1, 0};
    atomic_init(&job.k, 0);
    if (pool_nosplit || (size_t)T * (size_t)in * (size_t)out * (size_t)np < 500000 || out < 64 || !pool_ready()) {
        amx8_run(&job);
        return;
    }
    job.parts = np == 1 ? pool_threads() : (pool_threads() + np - 1) / np; /* np products give parts by themselves */
    pool_run(amx8_run, &job);
}

/* Attention of one text, its heads in parts. */
typedef struct AttJob {
    const float *Q, *K, *V;
    float *ctx;
    int T, H, heads, parts;
    atomic_int k;
} AttJob;

static void att_run(void *arg) {
    AttJob *j = arg;
    for (int k; (k = atomic_fetch_add(&j->k, 1)) < j->parts;) {
        amx_attention(j->Q, j->K, j->V, j->T, j->H, j->heads, j->heads * k / j->parts, j->heads * (k + 1) / j->parts, j->ctx);
    }
}

static void attention8(const Bert *m, const Work8 *w, size_t off, int T) {
    AttJob job = {w->Q + off, w->K + off, w->V + off, w->C + off, T, m->hidden, m->heads, 1, 0};
    atomic_init(&job.k, 0);
    if (pool_nosplit || T < 32 || m->heads < 2 || !pool_ready()) {
        att_run(&job);
        return;
    }
    job.parts = pool_threads() < m->heads ? pool_threads() : m->heads;
    pool_run(att_run, &job);
}

void bert8_layer(const Bert *m, const BertLayer *L, float *X, const int *lens, int nb, int rows, Work8 **work) {
    const int H = m->hidden, I = m->inter;
    const size_t h = (size_t)H;
    if (!*work) *work = work8_make(m, lens, nb, rows);
    Work8 *w = *work;
    float *x = X;
    for (int b = 0; b < nb;) {
        int e = b, n = 0;
        do n += lens[e++];
        while (e < nb && n + lens[e] <= ATT_ROWS);
        act8_fill(w->x, x, n);
        linear8((Prod8[]){{L->q8, L->qb, w->Q}, {L->k8, L->kb, w->K}, {L->v8, L->vb, w->V}}, 3, w->x, n, H, H, NULL);
        for (size_t off = 0; b < e; off += (size_t)lens[b++] * h) attention8(m, w, off, lens[b]);
        act8_fill(w->x, w->C, n);
        linear8(&(Prod8){L->o8, L->ob, w->Q}, 1, w->x, n, H, H, NULL);
        for (int t = 0; t < n; t++, x += h) bert_add_layernorm(x, w->Q + (size_t)t * h, H, L->ln1w, L->ln1b, m->eps);
    }
    x = X;
    for (int r = 0; r < rows; r += FF_ROWS) {
        const int n = rows - r < FF_ROWS ? rows - r : FF_ROWS;
        act8_fill(w->x, x, n);
        act8_begin(w->mid, n);
        linear8(&(Prod8){L->i8, L->ib, NULL}, 1, w->x, n, H, I, w->mid);
        act8_end(w->mid);
        linear8(&(Prod8){L->o28, L->o2b, w->Q}, 1, w->mid, n, I, H, NULL);
        for (int t = 0; t < n; t++, x += h) bert_add_layernorm(x, w->Q + (size_t)t * h, H, L->ln2w, L->ln2b, m->eps);
    }
}
