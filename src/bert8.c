/* The encoder in 8 bits (embed method bert_amx8): see bert_int.h and
 * amx8.h. The rows of a batch pass in groups that fit the second-level
 * cache together with the weights they meet: whole texts up to ATT_ROWS
 * rows for attention, FF_ROWS rows for the feed-forward part, whose
 * numbers in between are 4 × as wide. A batch is one thread's (bert.c
 * gives every thread its batches); a single text is shared: a short one,
 * whose time goes into reading the weights, by outputs, so that every
 * thread reads its share of them; a longer one by rows. */
#include "bert_int.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#include "bert_ops.h"
#include "bert_pool.h"

static size_t layer_room(const Bert *m) {
    return 4 * amx8_room(m->hidden, m->hidden) + amx8_room(m->inter, m->hidden) + amx8_room(m->hidden, m->inter);
}

/* In 2 MB pages where the system gives them: with small ones, whose
 * places in memory are accidental, one layer's weights (1.8 MB of the 2 MB
 * of a second-level cache) push each other out. */
void *bert8_room(const Bert *m) {
    const size_t large = 2u << 20, n = (layer_room(m) * (size_t)m->layers + large - 1) / large * large;
    void *p = aligned_alloc(large, n);
    if (!p) die("out of memory");
#ifdef MADV_HUGEPAGE
    madvise(p, n, MADV_HUGEPAGE); /* (only a wish) */
#endif
    return p;
}

/* The matrices one behind the other as they are used. */
void bert8_pack(Bert *m, int l) {
    const int H = m->hidden, I = m->inter;
    const size_t h2 = amx8_room(H, H);
    BertLayer *L = &m->L[l];
    char *at = (char *)m->tiles8 + layer_room(m) * (size_t)l;
    L->q8 = amx8_pack(L->qw, H, H, at);
    L->k8 = amx8_pack(L->kw, H, H, at + h2);
    L->v8 = amx8_pack(L->vw, H, H, at + 2 * h2);
    L->o8 = amx8_pack(L->ow, H, H, at + 3 * h2);
    L->i8 = amx8_pack(L->iw, I, H, at + 4 * h2);
    L->o28 = amx8_pack(L->o2w, H, I, at + 4 * h2 + amx8_room(I, H));
}

/* Rounding errors add up from product to product. As noise (its share of
 * the squares): about 2e-4 for the inputs of each of a layer's 6 products,
 * whatever the model, and what amx8_noise says for the weights. minilm has
 * 0.011 in all, and its vectors' worst cosine to those in f32 is 0.997; a
 * model with three times that, because it has more layers or a few weights
 * far larger than the rest, is better off in bf16. */
bool bert8_exact_enough(const Bert *m) {
    float noise = 0;
    for (const BertLayer *L = m->L; L < m->L + m->layers; L++) {
        const Amx8Mat *all[] = {L->q8, L->k8, L->v8, L->o8, L->i8, L->o28};
        for (int i = 0; i < 6; i++) noise += 2.2e-4f + amx8_noise(all[i]);
    }
    return noise < 0.03f;
}

void bert8_free(BertLayer *L) {
    amx8_free(L->q8);
    amx8_free(L->k8);
    amx8_free(L->v8);
    amx8_free(L->o8);
    amx8_free(L->i8);
    amx8_free(L->o28);
    L->q8 = L->k8 = L->v8 = L->o8 = L->i8 = L->o28 = NULL;
}

/* Rows of a group: attention (whole texts), feed-forward; and the text
 * from which on threads share the rows, not the outputs. */
enum { ATT_ROWS = 128, FF_ROWS = 64, SPLIT_ROWS = 48 };

/* One thread's inputs of products, GELU'd ones and results. */
typedef struct Scratch {
    Act8 *x, *mid;
    float *Y;
} Scratch;

static Scratch scratch_make(const Bert *m, int rows) {
    return (Scratch){act8_make(rows, m->hidden, false), act8_make(rows < FF_ROWS ? rows : FF_ROWS, m->inter, true),
                     xaligned(sizeof(float) * (size_t)rows * (size_t)m->hidden, 0)}; /* (whole lines are stored) */
}

static void scratch_free(Scratch *s) {
    act8_free(s->x);
    act8_free(s->mid);
    free(s->Y);
}

/* ---- products, their outputs shared by the threads ---- */

/* Up to 3 products of the same input. A part is a range of outputs of all
 * of them: whoever makes a head's queries has its keys and values in its
 * cache too when it takes the same part of the heads. */
typedef struct Prod8 {
    const Amx8Mat *A;
    const float *b;
    float *Y;
} Prod8;

typedef struct ProdJob {
    const Prod8 *p;
    const Act8 *X;
    Act8 *next; /* set: GELU'd into it instead of p's Y */
    int np, out;
    Parts parts;
} ProdJob;

static void prod_run(void *arg) {
    ProdJob *j = arg;
    int tried = 0;
    for (int k; (k = part_take(&j->parts, &tried)) >= 0;) {
        const int n = j->parts.n, o0 = (int)(((long long)j->out * k / n) & ~31LL);
        const int o1 = k + 1 == n ? j->out : (int)(((long long)j->out * (k + 1) / n) & ~31LL);
        for (const Prod8 *p = j->p; p < j->p + j->np; p++) {
            if (j->next) amx8_linear_gelu(p->A, j->X, p->b, o0, o1, j->next);
            else amx8_linear(p->A, j->X, p->b, o0, o1, p->Y);
        }
    }
}

/* Runs a job whose work is about `size` products; at most `most` parts. */
static int parts_for(size_t size, int most) {
    if (pool_nosplit || size < 500000 || !pool_ready()) return 1;
    const int n = pool_threads() < most ? pool_threads() : most;
    return n < PARTS_MOST ? n : PARTS_MOST;
}

static void run(void (*fn)(void *), void *job, int parts) {
    if (parts > 1) pool_run(fn, job);
    else fn(job);
}

/* The products p[0 … np) of the rows × in inputs X. */
static void products(const Prod8 *p, int np, const Act8 *X, int rows, int in, int out, Act8 *next) {
    ProdJob j = {.p = p, .X = X, .next = next, .np = np, .out = out};
    j.parts.n = parts_for((size_t)rows * (size_t)in * (size_t)out * (size_t)np, (out + 31) / 32);
    run(prod_run, &j, j.parts.n);
}

typedef struct AttJob {
    Attention a;
    Parts parts;
} AttJob;

static void att_run(void *arg) {
    AttJob *j = arg;
    int tried = 0;
    for (int k; (k = part_take(&j->parts, &tried)) >= 0;) {
        const Attention *a = &j->a;
        const int h0 = a->heads * k / j->parts.n, h1 = a->heads * (k + 1) / j->parts.n;
        amx_attention(a, h0, h1, 0, a->T);
    }
}

/* ---- the steps of a layer, for some rows ---- */

static void residual(const Bert *m, float *x, const float *y, int rows, const float *w, const float *b) {
    const size_t h = (size_t)m->hidden;
    for (size_t t = 0; t < (size_t)rows; t++) bert_add_layernorm(x + t * h, y + t * h, m->hidden, w, b, m->eps);
}

static void step_qkv(const Bert *m, const BertLayer *L, const float *x, int rows, Scratch *s, float *Q, float *K, float *V) {
    act8_fill(s->x, x, rows);
    products((Prod8[]){{L->q8, L->qb, Q}, {L->k8, L->kb, K}, {L->v8, L->vb, V}}, 3, s->x, rows, m->hidden, m->hidden, NULL);
}

/* ctx: what attention gave the rows. */
static void step_out(const Bert *m, const BertLayer *L, float *x, const float *ctx, int rows, Scratch *s) {
    act8_fill(s->x, ctx, rows);
    products(&(Prod8){L->o8, L->ob, s->Y}, 1, s->x, rows, m->hidden, m->hidden, NULL);
    residual(m, x, s->Y, rows, L->ln1w, L->ln1b);
}

static void step_feed_forward(const Bert *m, const BertLayer *L, float *x, int rows, Scratch *s) {
    for (int r = 0; r < rows; r += FF_ROWS, x += (size_t)FF_ROWS * (size_t)m->hidden) {
        const int n = rows - r < FF_ROWS ? rows - r : FF_ROWS;
        act8_fill(s->x, x, n);
        act8_begin(s->mid, n);
        products(&(Prod8){L->i8, L->ib, NULL}, 1, s->x, n, m->hidden, m->inter, s->mid);
        act8_end(s->mid);
        products(&(Prod8){L->o28, L->o2b, s->Y}, 1, s->mid, n, m->inter, m->hidden, NULL);
        residual(m, x, s->Y, n, L->ln2w, L->ln2b);
    }
}

/* ---- one longer text on several threads ---- */

/* Every thread keeps to its rows, which stay in its cache: step l is the
 * second half of layer l − 1 (from attention on, which reads the others'
 * keys and values) and the queries, keys and values of layer l. The keys
 * and values for all lie in two rooms in turn: some thread may still read
 * the old ones. */
typedef struct TextJob {
    const Bert *m;
    float *X, *Q, *K, *V, *C;
    void *keys[2];
    Scratch *s; /* per part */
    int T, step;
    Parts parts;
} TextJob;

static void text_run(void *arg) {
    TextJob *j = arg;
    const Bert *m = j->m;
    const bool before = pool_nosplit;
    int tried = 0;
    pool_nosplit = true;
    for (int k; (k = part_take(&j->parts, &tried)) >= 0;) {
        const int n = j->parts.n, l = j->step;
        const int r0 = (j->T * k / n + 8) / 16 * 16, r1 = k + 1 == n ? j->T : (j->T * (k + 1) / n + 8) / 16 * 16;
        const size_t at = (size_t)r0 * (size_t)m->hidden;
        if (l > 0) {
            const Attention a = {j->Q + at, NULL, NULL, j->keys[(l - 1) & 1], j->C + at, j->T, m->hidden, m->heads};
            amx_attention(&a, 0, m->heads, r0, r1);
            step_out(m, &m->L[l - 1], j->X + at, j->C + at, r1 - r0, &j->s[k]);
            step_feed_forward(m, &m->L[l - 1], j->X + at, r1 - r0, &j->s[k]);
        }
        if (l == m->layers) continue;
        step_qkv(m, &m->L[l], j->X + at, r1 - r0, &j->s[k], j->Q + at, j->K + at, j->V + at);
        amx_keys(j->keys[l & 1], j->K + at, j->V + at, j->T, m->hidden, m->heads, r0, r1);
    }
    pool_nosplit = before;
}

static void encode_text(const Bert *m, float *X, int T, int parts) {
    const size_t size = (size_t)T * (size_t)m->hidden;
    float *room = xaligned(sizeof(float) * size * 4, 0);
    TextJob j = {.m = m, .X = X, .Q = room, .K = room + size, .V = room + 2 * size, .C = room + 3 * size, .T = T};
    for (int i = 0; i < 2; i++) j.keys[i] = xaligned(amx_keys_room(T, m->hidden, m->heads), 0);
    j.s = xmalloc(sizeof *j.s * (size_t)parts);
    for (int k = 0; k < parts; k++) j.s[k] = scratch_make(m, T / parts + 16);
    for (j.step = 0; j.step <= m->layers; j.step++) {
        memset(&j.parts, 0, sizeof j.parts);
        j.parts.n = parts;
        pool_run(text_run, &j);
    }
    for (int k = 0; k < parts; k++) scratch_free(&j.s[k]);
    free(j.s);
    free(j.keys[0]);
    free(j.keys[1]);
    free(room);
}

/* ---- one short text on two threads, as tensor-parallel inference ----
 * (exploration) A short text's time goes into reading the weights; split
 * by outputs, every product's halves crossed between the cores and every
 * product was a helper job. Here each thread has its own copy of the
 * rows and its half of the heads: queries, keys, values and attention for
 * them, then the output product of its half of the inputs (sums of half,
 * one thread adds the bias); the first feed-forward product makes its half
 * of the outputs, the second reads them as its half of the inputs. Both
 * add the two halves' sums and do the layer norm themselves: two meetings
 * a layer, one helper job a text. */
typedef struct TpLane {
    float *x, *q, *k, *v, *c, *sum; /* T × hidden each (q, k, v, c: this half's columns) */
    Act8 *ax, *ac, *mid;
} TpLane;

typedef struct TpJob {
    const Bert *m;
    float *X;    /* in: the rows; out: lane 0's */
    float *y[2][2]; /* [lane][meeting]: sums over half the inputs */
    const float *zeros;
    TpLane lane[2];
    Parts parts;
    atomic_int arrived, round;
    int T;
} TpJob;

static void tp_meet(TpJob *j, int *round) {
    const int want = ++*round;
    if (atomic_fetch_add(&j->arrived, 1) == 1) {
        atomic_store(&j->arrived, 0);
        atomic_store(&j->round, want);
        return;
    }
    while (atomic_load(&j->round) != want) {
#if defined(__x86_64__)
        __builtin_ia32_pause();
#endif
    }
}

/* x = layernorm(x + a + b) for the rows. */
static void tp_norm(const Bert *m, float *x, float *sum, const float *a, const float *b, int T, const float *w,
                    const float *bias) {
    const size_t n = (size_t)T * (size_t)m->hidden;
    for (size_t i = 0; i < n; i++) sum[i] = a[i] + b[i];
    residual(m, x, sum, T, w, bias);
}

static void tp_run(void *arg) {
    TpJob *j = arg;
    int tried = 0;
    const int me = part_take(&j->parts, &tried);
    if (me < 0) return;
    const Bert *m = j->m;
    const int T = j->T, H = m->hidden, I = m->inter, H2 = H / 2, I2 = I / 2, h0 = m->heads / 2 * me;
    TpLane *ln = &j->lane[me];
    int round = 0;
    memcpy(ln->x, j->X, sizeof(float) * (size_t)T * (size_t)H);
    for (const BertLayer *L = m->L; L < m->L + m->layers; L++) {
        act8_fill(ln->ax, ln->x, T);
        amx8_linear(L->q8, ln->ax, L->qb, me * H2, me * H2 + H2, ln->q);
        amx8_linear(L->k8, ln->ax, L->kb, me * H2, me * H2 + H2, ln->k);
        amx8_linear(L->v8, ln->ax, L->vb, me * H2, me * H2 + H2, ln->v);
        const Attention at = {ln->q, ln->k, ln->v, NULL, ln->c, T, H, m->heads};
        amx_attention(&at, h0, h0 + m->heads / 2, 0, T);
        act8_fill(ln->ac, ln->c, T); /* (the other half's columns stay 0) */
        amx8_linear(L->o8, ln->ac, me ? j->zeros : L->ob, 0, H, j->y[me][0]);
        tp_meet(j, &round);
        tp_norm(m, ln->x, ln->sum, j->y[0][0], j->y[1][0], T, L->ln1w, L->ln1b);
        act8_fill(ln->ax, ln->x, T);
        act8_begin(ln->mid, T);
        amx8_linear_gelu(L->i8, ln->ax, L->ib, me * I2, me * I2 + I2, ln->mid);
        act8_end(ln->mid);
        amx8_linear(L->o28, ln->mid, me ? j->zeros : L->o2b, 0, H, j->y[me][1]);
        tp_meet(j, &round);
        tp_norm(m, ln->x, ln->sum, j->y[0][1], j->y[1][1], T, L->ln2w, L->ln2b);
    }
    if (me == 0) memcpy(j->X, ln->x, sizeof(float) * (size_t)T * (size_t)H);
}

static bool tp_fits(const Bert *m, int T) {
    static int on = -1;
    if (on < 0) on = getenv("MINIDB_EMBED_TP") ? atoi(getenv("MINIDB_EMBED_TP")) : 0; /* (exploration: off, no gain) */
    return on && T <= 32 && m->heads % 2 == 0 && m->hidden % 128 == 0 && m->inter % 128 == 0 && !pool_nosplit &&
           pool_ready() && pool_threads() >= 2;
}

static void encode_tp(const Bert *m, float *X, int T) {
    const int H = m->hidden, I = m->inter;
    const size_t n = (size_t)T * (size_t)H;
    float *room = xaligned(sizeof(float) * (n * 16 + (size_t)H), 0);
    memset(room, 0, sizeof(float) * (n * 16 + (size_t)H));
    TpJob j = {.m = m, .X = X, .T = T, .zeros = room + 16 * n, .parts = {.n = 2}};
    for (int l = 0; l < 2; l++) {
        float *r = room + (size_t)l * 6 * n;
        j.lane[l] = (TpLane){r, r + n, r + 2 * n, r + 3 * n, r + 4 * n, r + 5 * n, act8_make(T, H, false),
                             act8_make(T, H, false), act8_make(T, I, true)};
        act8_inputs(j.lane[l].ac, l * (H / 2), (l + 1) * (H / 2));
        act8_inputs(j.lane[l].mid, l * (I / 2), (l + 1) * (I / 2));
        j.y[l][0] = room + (12 + 2 * (size_t)l) * n, j.y[l][1] = room + (13 + 2 * (size_t)l) * n;
    }
    atomic_init(&j.arrived, 0);
    atomic_init(&j.round, 0);
    pool_run(tp_run, &j);
    for (int l = 0; l < 2; l++) {
        act8_free(j.lane[l].ax);
        act8_free(j.lane[l].ac);
        act8_free(j.lane[l].mid);
    }
    free(room);
}

/* ---- any texts ---- */

void bert8_encode(const Bert *m, float *X, const int *lens, int nb, int rows) {
    const size_t h = (size_t)m->hidden;
    if (nb == 1 && tp_fits(m, rows)) {
        encode_tp(m, X, rows);
        return;
    }
    if (nb == 1 && rows >= SPLIT_ROWS) {
        const int parts = parts_for((size_t)rows * h * h, rows / 24);
        if (parts > 1) {
            encode_text(m, X, rows, parts);
            return;
        }
    }
    int most = ATT_ROWS;
    for (int b = 0; b < nb; b++) most = lens[b] > most ? lens[b] : most;
    most = rows < most ? rows : most;
    Scratch s = scratch_make(m, most);
    const size_t size = (size_t)most * h;
    float *Q = xaligned(sizeof(float) * size * 4, 0), *K = Q + size, *V = K + size, *C = V + size;
    for (const BertLayer *L = m->L; L < m->L + m->layers; L++) {
        float *x = X;
        for (int b = 0; b < nb;) {
            int e = b, n = 0;
            do n += lens[e++];
            while (e < nb && n + lens[e] <= ATT_ROWS);
            step_qkv(m, L, x, n, &s, Q, K, V);
            for (size_t at = 0; b < e; at += (size_t)lens[b++] * h) {
                AttJob j = {.a = {Q + at, K + at, V + at, NULL, C + at, lens[b], m->hidden, m->heads}};
                j.parts.n = parts_for((size_t)lens[b] * h * h, m->heads);
                run(att_run, &j, j.parts.n);
            }
            step_out(m, L, x, C, n, &s);
            x += (size_t)n * h;
        }
        step_feed_forward(m, L, X, rows, &s);
    }
    scratch_free(&s);
    free(Q);
}
