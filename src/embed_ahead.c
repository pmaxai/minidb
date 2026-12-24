/* The embed() calls of statements that wait: see embed_ahead.h. */
#include "embed_ahead.h"

#include <pthread.h>
#include <sched.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "arena.h"
#include "embed_int.h"
#include "hashmap.h"
#include "lexer.h"
#include "methods.h"
#include "threads.h"
#include "util.h"

bool embed_ahead_on(void) {
    static int on = -1;
    int v = __atomic_load_n(&on, __ATOMIC_RELAXED);
    if (v < 0) {
        v = strcmp(default_method("embed_queries"), "single") != 0;
        __atomic_store_n(&on, v, __ATOMIC_RELAXED);
    }
    return v;
}

/* ---- the texts noted ---- */

typedef enum { A_WAITS, A_MAKING, A_MADE } AheadState;

typedef struct Ahead {
    size_t model; /* its place among the models (embed_int.h) */
    char *text;
    size_t n;
    float *vec; /* once made, for the threads that wait for it (the others find a recent result) */
    AheadState state;
    int users;  /* threads in embed_ahead_take with it */
} Ahead;

enum {
    AHEAD_MOST = 256,       /* noted and not made at a time: further ones are made alone, as ever */
    BATCH_TEXTS = 64,       /* texts of one batch at most, */
    BATCH_BYTES = 16 << 10, /* and their bytes (some 4000 tokens: a first answer waits for all of them) */
    GATHER_NS = 100000,     /* a batch's maker waits this long at most for statements being looked through */
};

static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER; /* everything below; never taken inside embed.c's turn */
static pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
static VEC(Ahead *) aheads; /* in the order noted */
static HashMap *by_text;    /* per model: text → Ahead */
static size_t by_models;
static size_t waiting;      /* aheads.len, read without the lock */
static bool making;         /* a batch is being made, */
static BertBatch *batch;    /* and may be joined; */
static int workers;         /* the threads at work on it */
static bool more;           /* embed_ahead_coming (read without the lock) */
static uint64_t counts[EMBED_AHEAD_COUNTS];

bool embed_ahead_waiting(void) { return __atomic_load_n(&waiting, __ATOMIC_RELAXED) != 0; }

void embed_ahead_coming(bool on) {
    if (__atomic_load_n(&more, __ATOMIC_RELAXED) != on) __atomic_store_n(&more, on, __ATOMIC_RELEASE);
}

void embed_ahead_counts(uint64_t out[EMBED_AHEAD_COUNTS]) {
    pthread_mutex_lock(&mu);
    memcpy(out, counts, sizeof counts);
    pthread_mutex_unlock(&mu);
}

/* The model need not be loaded: the statement that asks first loads it. */
static void note(const ModelInfo *info, const char *text, size_t n) {
    if (strcmp(info->kind, "static") == 0 || n > embed_recent_max()) return; /* (what is made must stay findable) */
    pthread_mutex_lock(&mu);
    if (!by_text) {
        by_models = embed_models();
        by_text = xcalloc(by_models + 1, sizeof *by_text);
    }
    const size_t model = embed_info_index(info);
    HashMap *by = &by_text[model];
    void *have;
    if (aheads.len < AHEAD_MOST && !(by->slots && hm_get(by, text, n, &have))) {
        Ahead *w = xcalloc(1, sizeof *w);
        w->model = model;
        w->text = xmalloc(n + 1);
        if (n) memcpy(w->text, text, n);
        w->text[n] = 0;
        w->n = n;
        if (!by->slots) hm_init(by, false);
        hm_put(by, text, n, w);
        vec_push(&aheads, w);
        __atomic_store_n(&waiting, aheads.len, __ATOMIC_RELAXED);
        counts[0]++;
    }
    pthread_mutex_unlock(&mu);
}

static void ahead_free(Ahead *w) {
    free(w->text);
    free(w->vec);
    free(w);
}

/* Forgets w, which no thread uses. Lock held. */
static void drop(Ahead *w) {
    void *was;
    hm_remove(&by_text[w->model], w->text, w->n, &was);
    for (size_t i = 0; i < aheads.len; i++) {
        if (aheads.items[i] != w) continue;
        memmove(&aheads.items[i], &aheads.items[i + 1], sizeof(Ahead *) * (aheads.len - i - 1));
        aheads.len--;
        break;
    }
    __atomic_store_n(&waiting, aheads.len, __ATOMIC_RELAXED);
    ahead_free(w);
}

void embed_ahead_clear(void) {
    pthread_mutex_lock(&mu);
    while (making) pthread_cond_wait(&cv, &mu);
    for (size_t i = 0; i < aheads.len; i++) ahead_free(aheads.items[i]);
    vec_free(&aheads);
    for (size_t i = 0; by_text && i < by_models; i++) {
        if (by_text[i].slots) hm_free(&by_text[i]);
    }
    free(by_text);
    by_text = NULL;
    __atomic_store_n(&waiting, 0, __ATOMIC_RELAXED);
    pthread_mutex_unlock(&mu);
}

/* ---- making them ---- */

/* Lets the thread that hands statements out note those it has (a
 * microsecond or two each) before a batch is made of the first of them.
 * Lock held, and let go of meanwhile. */
static void gather(void) {
    pthread_mutex_unlock(&mu);
    struct timespec t0, t;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (int i = 1; __atomic_load_n(&more, __ATOMIC_ACQUIRE); i++) {
        if (i % 64) continue;
        clock_gettime(CLOCK_MONOTONIC, &t);
        if ((t.tv_sec - t0.tv_sec) * 1000000000LL + (t.tv_nsec - t0.tv_nsec) > GATHER_NS) break;
        sched_yield();
    }
    pthread_mutex_lock(&mu);
}

/* Makes the batch of `first` and of the texts of its model that wait: this
 * thread, and those that ask for one of them meanwhile. Lock held, and let
 * go of while the batch is made. */
static void make(LoadedModel *m, Ahead *first) {
    const size_t dims = embed_dims(m);
    Ahead *take[BATCH_TEXTS];
    char *texts[BATCH_TEXTS];
    size_t lens[BATCH_TEXTS], k = 0, bytes = first->n;
    take[k++] = first;
    for (size_t i = 0; i < aheads.len && k < BATCH_TEXTS; i++) {
        Ahead *w = aheads.items[i];
        if (w == first || w->model != first->model || w->state != A_WAITS || bytes + w->n > BATCH_BYTES) continue;
        bytes += w->n;
        take[k++] = w;
    }
    for (size_t i = 0; i < k; i++) {
        take[i]->state = A_MAKING;
        texts[i] = take[i]->text;
        lens[i] = take[i]->n;
    }
    making = true;
    pthread_mutex_unlock(&mu);

    /* (a text some statement made on its own meanwhile is not made again) */
    float *vecs = xmalloc(sizeof(float) * dims * k);
    bool have[BATCH_TEXTS];
    embed_recent_find(m, texts, lens, k, vecs, have);
    IdVec ids[BATCH_TEXTS];
    const int32_t *idp[BATCH_TEXTS];
    int rows[BATCH_TEXTS];
    size_t at[BATCH_TEXTS], nb = 0;
    for (size_t i = 0; i < k; i++) {
        if (have[i]) continue;
        ids[nb] = (IdVec){0};
        embed_ids(m, texts[i], lens[i], &ids[nb]);
        idp[nb] = ids[nb].items;
        rows[nb] = (int)ids[nb].len;
        at[nb++] = i;
    }
    float *made = xmalloc(sizeof(float) * dims * (nb ? nb : 1));
    BertBatch *b = nb ? bert_batch_new(embed_bert(m), idp, rows, (int)nb, made, threads_max()) : NULL;
    pthread_mutex_lock(&mu);
    batch = b;
    workers = 1;
    counts[1] += nb;
    counts[2] += nb > 0;
    pthread_cond_broadcast(&cv); /* (whoever asked for one of its texts while the ids were made can go in now) */
    pthread_mutex_unlock(&mu);
    if (b) bert_batch_work(b);
    pthread_mutex_lock(&mu);
    batch = NULL; /* (nobody else goes in now) */
    workers--;
    while (workers > 0) pthread_cond_wait(&cv, &mu);
    pthread_mutex_unlock(&mu);
    for (size_t j = 0; j < nb; j++) {
        float *v = vecs + at[j] * dims;
        memcpy(v, made + j * dims, sizeof(float) * dims);
        embed_finish(m, v);
        vec_free(&ids[j]);
    }
    embed_recent_keep(m, texts, lens, k, vecs, have);
    bert_batch_free(b);
    free(made);

    pthread_mutex_lock(&mu);
    for (size_t i = 0; i < k; i++) {
        take[i]->state = A_MADE;
        if (!take[i]->users) { /* (its statement has not asked yet: it will find the recent result) */
            drop(take[i]);
            continue;
        }
        take[i]->vec = xmalloc(sizeof(float) * dims);
        memcpy(take[i]->vec, vecs + i * dims, sizeof(float) * dims);
    }
    making = false;
    pthread_cond_broadcast(&cv);
    free(vecs);
}

bool embed_ahead_take(LoadedModel *m, const char *text, size_t n, float *out) {
    pthread_mutex_lock(&mu);
    void *v = NULL;
    HashMap *by = by_text ? &by_text[embed_model_index(m)] : NULL;
    Ahead *w = by && by->slots && hm_get(by, text, n, &v) ? v : NULL;
    if (!w) {
        pthread_mutex_unlock(&mu);
        return false;
    }
    w->users++;
    bool gathered = false;
    while (w->state != A_MADE) {
        if (w->state == A_WAITS && !making) {
            if (!gathered && __atomic_load_n(&more, __ATOMIC_ACQUIRE)) {
                gather(); /* (once; another thread may have begun meanwhile) */
                gathered = true;
            } else {
                make(m, w);
            }
        } else if (w->state == A_MAKING && batch) {
            BertBatch *b = batch;
            workers++;
            counts[3]++;
            pthread_mutex_unlock(&mu);
            bert_batch_work(b);
            pthread_mutex_lock(&mu);
            workers--;
            pthread_cond_broadcast(&cv);
            while (w->state == A_MAKING) pthread_cond_wait(&cv, &mu);
        } else {
            pthread_cond_wait(&cv, &mu); /* (its batch, or the one before its own, ends) */
        }
    }
    memcpy(out, w->vec, sizeof(float) * embed_dims(m));
    if (--w->users == 0) drop(w);
    pthread_mutex_unlock(&mu);
    return true;
}

/* ---- looking through a statement ---- */

/* Is "embed" in s, in any case, around a letter b (`b` or `B`)? Numbers
 * have none, so the 384 of a vector cost two memchr. */
static bool mentions(const char *s, size_t n, char b) {
    if (n < 5) return false;
    const char *end = s + n - 2;
    for (const char *p = s + 2; p < end && (p = memchr(p, b, (size_t)(end - p))) != NULL; p++) {
        if ((p[-2] | 32) == 'e' && (p[-1] | 32) == 'm' && (p[1] | 32) == 'e' && (p[2] | 32) == 'd') return true;
    }
    return false;
}

/* The text of a string token ('' is one quote), in a. */
static const char *literal(Arena *a, const Token *t, size_t *len) {
    char *out = arena_alloc_raw(a, t->n);
    size_t o = 0;
    const char *s = t->p + 1, *end = t->p + t->n - 1;
    while (s < end) {
        const char *q = memchr(s, '\'', (size_t)(end - s));
        const size_t run = q ? (size_t)(q - s) + 1 : (size_t)(end - s);
        memcpy(out + o, s, run);
        o += run;
        s += run + (q ? 1 : 0);
    }
    out[o] = 0;
    *len = o;
    return out;
}

/* embed(arg[0] [, arg[1] [, arg[2]]]) as functions.c fn_embed reads it. */
static void call(Arena *a, const Token *arg, int n) {
    size_t tn, mn = 0, pn = 0, len;
    const char *text = literal(a, &arg[0], &tn);
    const char *model = n >= 2 ? literal(a, &arg[1], &mn) : NULL;
    const char *purpose = n >= 3 ? literal(a, &arg[2], &pn) : NULL;
    if (model && strlen(model) != mn) return; /* (a zero byte in the name: not ours to read) */
    DbError ignored = {0};
    const ModelInfo *info = embed_model_info(model, &ignored, 0);
    if (!info) return;
    text = embed_with_prompt(info, purpose, pn, text, tn, a, &len);
    if (!embed_recent_has(info, text, len)) note(info, text, len); /* (a text asked for before is there already) */
}

void embed_ahead_scan(const char *sql, size_t len) {
    if (!mentions(sql, len, 'b') && !mentions(sql, len, 'B')) return;
    Arena a;
    arena_init(&a, 1024);
    Lexer lx;
    lexer_init(&lx, sql, len);
    Token t = lexer_next(&lx);
    while (t.kind != TK_EOF && t.kind != TK_ERROR) {
        if (!tok_is_kw(&t, "embed")) {
            t = lexer_next(&lx);
            continue;
        }
        t = lexer_next(&lx);
        if (!tok_is_op(&t, "(")) continue;
        Token arg[3];
        int n = 0;
        bool whole = false;
        for (;;) {
            t = lexer_next(&lx);
            if (t.kind != TK_STRING || n == 3) break;
            arg[n++] = t;
            t = lexer_next(&lx);
            if (tok_is_op(&t, ")")) whole = true;
            if (whole || !tok_is_op(&t, ",")) break;
        }
        if (whole) call(&a, arg, n);
    }
    arena_free(&a);
}
