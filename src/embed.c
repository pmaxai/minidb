/* Text → vector with the built-in models: see embed.h. */
#include "embed.h"
#include "catalog.h" /* rows_threaded */

#if defined(__x86_64__) || defined(__i386__)
#include <immintrin.h>
#endif

#include <limits.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bert.h"
#include "bert_pool.h"
#include "embed_ahead.h"
#include "embed_int.h"
#include "threads.h"
#include "hashmap.h"
#include "json.h"
#include "neon.h"
#include "safetensors.h"
#include "strbuf.h"
#include "textutil.h"
#include "tokenizer.h"
#include "util.h"

struct LoadedModel {
    const ModelInfo *info;
    Tokenizer *tok;
    const float *emb;    /* static: rows × dims, in st's mapping or emb_owned */
    float *emb_owned;
    SafeTensors st;      /* static: open while emb points into it */
    bool st_open;
    size_t rows;
    bool normalize;
    size_t cut_chars;    /* static: text cut to this many characters first */
    Bert *bert;          /* transformer */
    HashMap recent[2];   /* recent results, text → malloc'd vector: [0] new, [1] old */
};

/* Recent results (embed() is a pure function of model and text): an
 * agent's query text is often embedded again (a retry, the same text in
 * two CTEs, a check before the real query). Two generations of at most
 * RECENT_GEN texts each approximate LRU at O(1): a hit in the old one
 * moves to the new one; when the new one is full the old one is freed.
 * Texts over RECENT_KEY_MAX bytes are not kept (memory bound). */
enum { RECENT_GEN = 512, RECENT_KEY_MAX = 8192 };

/* One thread at a time uses the models (each computation spreads over all
 * cores itself) and what this file keeps: in the server a waiting one
 * gets its turn before the one that just let go (a bulk INSERT computes
 * its texts in several turns, so queries do not wait for all of it). */
static pthread_mutex_t turn_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t turn_cv = PTHREAD_COND_INITIALIZER;
static uint64_t turn_next, turn_now;

static void enter(void) {
    pthread_mutex_lock(&turn_mu);
    uint64_t mine = turn_next++;
    while (turn_now != mine) pthread_cond_wait(&turn_cv, &turn_mu);
    pthread_mutex_unlock(&turn_mu);
}

static void leave(void) {
    pthread_mutex_lock(&turn_mu);
    turn_now++;
    if (turn_next != turn_now) pthread_cond_broadcast(&turn_cv);
    pthread_mutex_unlock(&turn_mu);
}

/* The vectors embed_prefetch computed for this thread's statement: per
 * model (index in known), text → malloc'd vector (NULL: being made). */
static _Thread_local HashMap *pre;
static _Thread_local size_t npre;

static void recent_free_gen(HashMap *h) {
    const HmEntry *e;
    for (size_t it = 0; hm_next(h, &it, &e);) free(e->value);
    hm_free(h);
    memset(h, 0, sizeof *h);
}

static const float *recent_get(LoadedModel *m, const char *text, size_t n) {
    void *v;
    if (n > RECENT_KEY_MAX) return NULL;
    if (m->recent[0].slots && hm_get(&m->recent[0], text, n, &v)) return v;
    if (!m->recent[1].slots || !hm_remove(&m->recent[1], text, n, &v)) return NULL;
    if (!m->recent[0].slots) hm_init(&m->recent[0], false);
    hm_put(&m->recent[0], text, n, v);
    return v;
}

static void recent_put(LoadedModel *m, const char *text, size_t n, const float *vec) {
    if (n > RECENT_KEY_MAX) return;
    if (!m->recent[0].slots) hm_init(&m->recent[0], false);
    if (m->recent[0].len >= RECENT_GEN) {
        recent_free_gen(&m->recent[1]);
        m->recent[1] = m->recent[0];
        hm_init(&m->recent[0], false);
    }
    size_t bytes = sizeof(float) * (size_t)m->info->dims;
    float *copy = xmalloc(bytes);
    memcpy(copy, vec, bytes);
    free(hm_put(&m->recent[0], text, n, copy));
}

static const JNode *read_json_in(Arena *a, const char *dir, const char *sub, const char *name) {
    char path[PATH_MAX];
    int pn = sub ? snprintf(path, sizeof path, "%s/%s/%s", dir, sub, name) : snprintf(path, sizeof path, "%s/%s", dir, name);
    if (pn < 0 || (size_t)pn >= sizeof path) return NULL;
    size_t n;
    char *text = read_whole_file(path, &n);
    if (!text) return NULL;
    const JNode *r = json_parse(a, text, n, NULL);
    free(text);
    return r;
}

/* sentence-transformers modules.json: pooling folder and Normalize. */
static bool load_transformer(LoadedModel *m, DbError *err, uint32_t off) {
    const ModelInfo *info = m->info;
    Arena a;
    arena_init(&a, 16 * 1024);
    const JNode *config = read_json_in(&a, info->dir, NULL, "config.json");
    const JNode *mods = read_json_in(&a, info->dir, NULL, "modules.json");
    const char *pool_dir = "1_Pooling";
    m->normalize = false;
    for (size_t i = 0; mods && mods->type == J_ARR && i < mods->len; i++) {
        const char *type = json_str(mods->items[i], "type", "");
        if (strstr(type, "Pooling")) pool_dir = json_str(mods->items[i], "path", pool_dir);
        if (strstr(type, "Normalize")) m->normalize = true;
    }
    const JNode *pool = read_json_in(&a, info->dir, pool_dir, "config.json");
    BertPooling pooling = json_bool(pool, "pooling_mode_cls_token", false)   ? POOL_CLS
                          : json_bool(pool, "pooling_mode_max_tokens", false) ? POOL_MAX
                                                                               : POOL_MEAN;
    char msg[256];
    m->bert = bert_load(info->dir, config, pooling, msg, sizeof msg);
    arena_free(&a);
    if (!m->bert) return db_error(err, "internal_error", off, "cannot load model %s: %s", info->name, msg);
    if (bert_hidden(m->bert) != info->dims) {
        return db_error(err, "internal_error", off, "model %s: hidden size %d but %d dims", info->name,
                        bert_hidden(m->bert), info->dims);
    }
    return true;
}

static ModelList *known;
static LoadedModel **loaded; /* parallel to known->m */
static char (*fingerprints)[17]; /* parallel to known->m; "" = not computed */

static void model_list_hint(DbError *err) {
    StrBuf sb;
    sb_init(&sb);
    for (size_t i = 0; known && i < known->n; i++) sb_printf(&sb, "%s%s", i ? ", " : "", known->m[i].name);
    if (known && known->n) db_error_hint(err, "available models: %s", sb_cstr(&sb));
    else db_error_hint(err, "no models found; put them in models/ next to the program or set MINIDB_MODELS");
    sb_free(&sb);
}

static HashMap *pre_of(const LoadedModel *m) {
    if (!pre) {
        npre = known->n;
        pre = xcalloc(npre + 1, sizeof *pre);
    }
    return &pre[m->info - known->m];
}

static void scan_once(void) {
    if (__atomic_load_n(&known, __ATOMIC_ACQUIRE)) return;
    enter();
    if (!known) {
        ModelList *l = models_scan();
        loaded = xcalloc(l->n ? l->n : 1, sizeof *loaded);
        fingerprints = xcalloc(l->n ? l->n : 1, sizeof *fingerprints);
        __atomic_store_n(&known, l, __ATOMIC_RELEASE);
    }
    leave();
}

const ModelInfo *embed_model_info(const char *name, DbError *err, uint32_t off) {
    scan_once();
    for (size_t i = 0; i < known->n; i++) {
        if (name ? strcmp(known->m[i].name, name) == 0 : known->m[i].is_default) return &known->m[i];
    }
    if (name) db_error(err, "no_such_model", off, "no such model: %s", name);
    else db_error(err, "no_such_model", off, "no default model: the models folder has no models");
    model_list_hint(err);
    return NULL;
}

static bool load_static(LoadedModel *m, DbError *err, uint32_t off) {
    const ModelInfo *info = m->info;
    char path[PATH_MAX], msg[256];
    int pn = snprintf(path, sizeof path, "%s/model.safetensors", info->dir);
    if (pn < 0 || (size_t)pn >= sizeof path || !st_open(&m->st, path, msg, sizeof msg)) {
        return db_error(err, "internal_error", off, "cannot load model %s: %s", info->name, msg);
    }
    m->st_open = true;
    const StTensor *t = st_find(&m->st, "embeddings");
    if (!t && m->st.n == 1) t = &m->st.t[0];
    bool ok = t && t->ndim == 2 && t->shape[1] == info->dims;
    if (ok) {
        m->rows = (size_t)t->shape[0];
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
        /* f32 rows are read in place (copying all 30 MB of potion made
         * the first embed() 15 ms; mapping its pages up front ~1 ms) */
        if (t->dtype == ST_F32 && (uintptr_t)t->data % _Alignof(float) == 0) {
            m->emb = (const float *)(const void *)t->data;
            st_prefault(&m->st, t->data, t->nbytes); /* else the first texts pay page faults */
        } else
#endif
        {
            m->emb_owned = xmalloc((size_t)t->count * sizeof(float));
            ok = st_to_f32(t, m->emb_owned);
            m->emb = m->emb_owned;
        }
    }
    if (!m->emb_owned && !ok) m->emb = NULL;
    if (m->emb_owned || !ok) {
        st_close(&m->st);
        m->st_open = false;
    }
    if (!ok) return db_error(err, "internal_error", off, "model %s: unsupported embeddings tensor", info->name);
    size_t n;
    int cn = snprintf(path, sizeof path, "%s/config.json", info->dir);
    char *text = cn > 0 && (size_t)cn < sizeof path ? read_whole_file(path, &n) : NULL;
    Arena a;
    arena_init(&a, 4096);
    const JNode *config = text ? json_parse(&a, text, n, NULL) : NULL;
    m->normalize = json_bool(config, "normalize", true);
    arena_free(&a);
    free(text);
    return true;
}

static void model_free(LoadedModel *m) {
    if (!m) return;
    tokenizer_free(m->tok);
    free(m->emb_owned);
    if (m->st_open) st_close(&m->st);
    bert_free(m->bert);
    free(m);
}

/* The tokenizer (JSON parsing, CPU) loads on its own thread while the
 * weights load (memory-bound packing for transformers): the first
 * embed() of minilm 13.6 -> ~10 ms. */
typedef struct TokLoad {
    const char *dir;
    Tokenizer *tok;
    char msg[256];
} TokLoad;

static void *tok_load_main(void *arg) {
    TokLoad *j = arg;
    j->tok = tokenizer_load(j->dir, j->msg, sizeof j->msg);
    return NULL;
}

static LoadedModel *load_model(const ModelInfo *info, DbError *err, uint32_t off) {
    size_t idx = (size_t)(info - known->m);
    if (loaded[idx]) return loaded[idx];
    LoadedModel *m = xcalloc(1, sizeof *m);
    m->info = info;
    TokLoad tl = {.dir = info->dir};
    pthread_t th;
    bool threaded = threads_max() > 1 && pthread_create(&th, NULL, tok_load_main, &tl) == 0;
    if (!threaded) tok_load_main(&tl);
    bool is_static = strcmp(info->kind, "static") == 0;
    DbError merr = {0};
    bool ok = is_static ? load_static(m, &merr, off) : load_transformer(m, &merr, off);
    if (threaded) pthread_join(th, NULL);
    m->tok = tl.tok;
    if (!m->tok) {
        db_error(err, "internal_error", off, "cannot load model %s: %s", info->name, tl.msg);
        model_free(m);
        return NULL;
    }
    if (!ok) {
        if (!err->set) *err = merr;
        model_free(m);
        return NULL;
    }
    /* model2vec cuts the text to max_length × median token length
     * characters before tokenizing */
    if (is_static) m->cut_chars = (size_t)info->max_tokens * tokenizer_median_chars(m->tok);
    __atomic_store_n(&loaded[idx], m, __ATOMIC_RELEASE);
    return m;
}

LoadedModel *embed_load(const ModelInfo *info, DbError *err, uint32_t off) {
    LoadedModel *m = __atomic_load_n(&loaded[info - known->m], __ATOMIC_ACQUIRE);
    if (m) return m;
    enter();
    m = load_model(info, err, off);
    leave();
    return m;
}

/* acc[d] += row[d] for d < dims in f32, each lane in token order (as
 * model2vec's float32 mean; the vector versions give the same sums as the
 * scalar one: no FMA, no reassociation). In doubles this was a third of a
 * potion embed(). */
#ifndef HAVE_NEON
static void add_row_scalar(float *acc, const float *row, int dims) {
    for (int d = 0; d < dims; d++) acc[d] += row[d];
}
#endif

#if defined(__x86_64__) || defined(__i386__)
__attribute__((target("avx512f"))) static void add_row_avx512(float *acc, const float *row, int dims) {
    int d = 0;
    for (; d + 16 <= dims; d += 16) _mm512_storeu_ps(acc + d, _mm512_add_ps(_mm512_loadu_ps(acc + d), _mm512_loadu_ps(row + d)));
    add_row_scalar(acc + d, row + d, dims - d);
}

__attribute__((target("avx2"))) static void add_row_avx2(float *acc, const float *row, int dims) {
    int d = 0;
    for (; d + 8 <= dims; d += 8) _mm256_storeu_ps(acc + d, _mm256_add_ps(_mm256_loadu_ps(acc + d), _mm256_loadu_ps(row + d)));
    add_row_scalar(acc + d, row + d, dims - d);
}
#endif

static void add_row(float *acc, const float *row, int dims) {
#if defined(__x86_64__) || defined(__i386__)
    static _Thread_local int level = -1;
    if (level < 0) level = __builtin_cpu_supports("avx512f") ? 2 : __builtin_cpu_supports("avx2") ? 1 : 0;
    if (level == 2) {
        add_row_avx512(acc, row, dims);
        return;
    }
    if (level == 1) {
        add_row_avx2(acc, row, dims);
        return;
    }
#endif
#ifdef HAVE_NEON
    neon_add_f32(acc, row, (uint32_t)dims);
#else
    add_row_scalar(acc, row, dims);
#endif
}

static bool embed_static(LoadedModel *m, const char *text, size_t n, float *out) {
    int dims = m->info->dims;
    size_t cut = utf8_offset(text, n, m->cut_chars);
    IdVec ids = {0};
    tokenizer_encode(m->tok, text, cut, &ids, 0);
    float stackacc[1024];
    float *acc = dims <= 1024 ? stackacc : xmalloc(sizeof(float) * (size_t)dims);
    memset(acc, 0, sizeof(float) * (size_t)dims);
    size_t used = 0;
    int32_t unk = tokenizer_unk(m->tok);
    for (size_t i = 0; i < ids.len && used < (size_t)m->info->max_tokens; i++) {
        int32_t id = ids.items[i];
        if (id == unk || id < 0 || (size_t)id >= m->rows) continue;
        add_row(acc, m->emb + (size_t)id * (size_t)dims, dims);
        used++;
    }
    double norm = 0;
    for (int d = 0; d < dims; d++) {
        double mean = used ? (double)acc[d] / (double)used : 0;
        out[d] = (float)mean;
        norm += mean * mean;
    }
    norm = sqrt(norm);
    if (m->normalize && norm > 0) {
        for (int d = 0; d < dims; d++) out[d] = (float)(((double)acc[d] / (double)used) / norm);
    }
    if (acc != stackacc) free(acc);
    vec_free(&ids);
    return true;
}

/* [CLS] tokens [SEP], cut so the whole sequence fits max_tokens (and the
 * position table). */
static void transformer_ids(LoadedModel *m, const char *text, size_t n, IdVec *ids) {
    const int32_t *before, *after;
    int nb, na;
    tokenizer_specials(m->tok, &before, &nb, &after, &na);
    int limit = m->info->max_tokens < bert_max_positions(m->bert) ? m->info->max_tokens : bert_max_positions(m->bert);
    for (int i = 0; i < nb; i++) vec_push(ids, before[i]);
    size_t room = limit > nb + na ? (size_t)(limit - nb - na) : 0;
    if (room) tokenizer_encode(m->tok, text, n, ids, room);
    for (int i = 0; i < na; i++) vec_push(ids, after[i]);
}

static void normalize_out(LoadedModel *m, float *out) {
    if (!m->normalize) return;
    int dims = m->info->dims;
    double norm = 0;
    for (int d = 0; d < dims; d++) norm += (double)out[d] * out[d];
    norm = sqrt(norm);
    if (norm > 0) {
        for (int d = 0; d < dims; d++) out[d] = (float)(out[d] / norm);
    }
}

/* The encoder, pooling and normalization. */
static void embed_transformer(LoadedModel *m, const char *text, size_t n, float *out) {
    IdVec ids = {0};
    transformer_ids(m, text, n, &ids);
    bert_embed(m->bert, ids.items, (int)ids.len, out);
    vec_free(&ids);
    normalize_out(m, out);
}

/* ---- for embed_ahead.c (embed_int.h) ---- */

const Bert *embed_bert(const LoadedModel *m) { return m->bert; }
size_t embed_model_index(const LoadedModel *m) { return (size_t)(m->info - known->m); }
size_t embed_info_index(const ModelInfo *info) { return (size_t)(info - known->m); }
size_t embed_models(void) { return known ? known->n : 0; }
size_t embed_dims(const LoadedModel *m) { return (size_t)m->info->dims; }
size_t embed_recent_max(void) { return RECENT_KEY_MAX; }
void embed_ids(LoadedModel *m, const char *text, size_t n, IdVec *ids) { transformer_ids(m, text, n, ids); }
void embed_finish(LoadedModel *m, float *vec) { normalize_out(m, vec); }

bool embed_recent_has(const ModelInfo *info, const char *text, size_t n) {
    LoadedModel *m = __atomic_load_n(&loaded[info - known->m], __ATOMIC_ACQUIRE);
    if (!m) return false;
    enter();
    const bool has = recent_get(m, text, n) != NULL;
    leave();
    return has;
}

void embed_recent_find(LoadedModel *m, char *const *texts, const size_t *lens, size_t n, float *vecs, bool *have) {
    const size_t bytes = sizeof(float) * (size_t)m->info->dims;
    enter();
    for (size_t i = 0; i < n; i++) {
        const float *seen = recent_get(m, texts[i], lens[i]);
        have[i] = seen != NULL;
        if (seen) memcpy((char *)vecs + i * bytes, seen, bytes);
    }
    leave();
}

void embed_recent_keep(LoadedModel *m, char *const *texts, const size_t *lens, size_t n, const float *vecs, const bool *skip) {
    const size_t dims = (size_t)m->info->dims;
    enter();
    for (size_t i = 0; i < n; i++) {
        if (!skip[i]) recent_put(m, texts[i], lens[i], vecs + i * dims);
    }
    leave();
}

bool embed_text(LoadedModel *m, const char *text, size_t n, float *out, DbError *err, uint32_t off) {
    (void)err;
    (void)off;
    void *have;
    if (pre && pre_of(m)->len && hm_get(pre_of(m), text, n, &have) && have) {
        memcpy(out, have, sizeof(float) * (size_t)m->info->dims);
        return true;
    }
    enter();
    const float *seen = recent_get(m, text, n);
    if (!seen && m->bert && embed_ahead_waiting()) {
        /* a text that waiting statements were seen to ask for: made with theirs */
        leave();
        if (embed_ahead_take(m, text, n, out)) return true;
        enter();
        seen = recent_get(m, text, n);
    }
    if (seen) {
        memcpy(out, seen, sizeof(float) * (size_t)m->info->dims);
    } else if (threads_alone) {
        /* one of several threads that each run a whole statement
         * (pipeline.c): it computes on its own, without the helpers, so
         * the others need not wait for it (as the threads of
         * bert_embed_many and of static_run compute side by side) */
        leave();
        if (m->bert) embed_transformer(m, text, n, out);
        else embed_static(m, text, n, out);
        enter();
        recent_put(m, text, n, out);
    } else {
        if (m->bert) embed_transformer(m, text, n, out);
        else embed_static(m, text, n, out);
        recent_put(m, text, n, out);
    }
    leave();
    return true;
}

/* Static models: the texts of one statement split between the main
 * thread and one helper (tokenizing and summing rows; texts are
 * independent). 100 potion texts per INSERT took ~2 ms on one core. */
typedef struct StaticJob {
    LoadedModel *m;
    const char *const *texts;
    const size_t *lens;
    float *outs;
    size_t lo, hi;
} StaticJob;

static void *static_run(void *arg) {
    StaticJob *j = arg;
    size_t dims = (size_t)j->m->info->dims;
    for (size_t i = j->lo; i < j->hi; i++) embed_static(j->m, j->texts[i], j->lens[i], j->outs + i * dims);
    return NULL;
}

static void static_prefetch(LoadedModel *m, const char *const *texts, const size_t *lens, size_t n) {
    if (n < 16) return; /* (a thread costs more than a few texts) */
    if (!pre_of(m)->slots) hm_init(pre_of(m), false);
    const char **uniq = xmalloc(sizeof(char *) * n);
    size_t *ul = xmalloc(sizeof(size_t) * n), k = 0;
    for (size_t i = 0; i < n; i++) {
        void *seen;
        if (hm_get(pre_of(m), texts[i], lens[i], &seen)) continue;
        hm_put(pre_of(m), texts[i], lens[i], NULL); /* placeholder: no duplicate work */
        uniq[k] = texts[i];
        ul[k++] = lens[i];
    }
    size_t dims = (size_t)m->info->dims;
    float *outs = xmalloc(sizeof(float) * dims * (k ? k : 1));
    int nt = threads_max();
    if ((size_t)nt > k / 8) nt = (int)(k / 8); /* (a thread costs more than a few texts) */
    if (nt < 1) nt = 1;
    StaticJob *jobs = xmalloc(sizeof *jobs * (size_t)nt);
    for (int t = 0; t < nt; t++) jobs[t] = (StaticJob){m, uniq, ul, outs, k * (size_t)t / (size_t)nt, k * (size_t)(t + 1) / (size_t)nt};
    threads_run(jobs, sizeof *jobs, nt, static_run);
    free(jobs);
    for (size_t i = 0; i < k; i++) {
        float *copy = xmalloc(sizeof(float) * dims);
        memcpy(copy, outs + i * dims, sizeof(float) * dims);
        hm_put(pre_of(m), uniq[i], ul[i], copy);
    }
    free(outs);
    free(uniq);
    free(ul);
}

static void prefetch_turn(LoadedModel *m, const char *const *texts, const size_t *lens, size_t n) {
    if (!m->bert) {
        static_prefetch(m, texts, lens, n);
        return;
    }
    if (n < 2 || n > INT32_MAX) return;
    if (!pre_of(m)->slots) hm_init(pre_of(m), false);
    IdVec *ids = xcalloc(n, sizeof *ids);
    const int32_t **idp = xcalloc(n, sizeof *idp);
    int *lp = xcalloc(n, sizeof *lp);
    size_t k = 0;
    for (size_t i = 0; i < n; i++) {
        void *seen;
        if (hm_get(pre_of(m), texts[i], lens[i], &seen)) continue;
        hm_put(pre_of(m), texts[i], lens[i], NULL); /* placeholder: no duplicate work */
        transformer_ids(m, texts[i], lens[i], &ids[k]);
        idp[k] = ids[k].items;
        lp[k] = (int)ids[k].len;
        k++;
    }
    size_t dims = (size_t)m->info->dims;
    float *outs = xmalloc(sizeof(float) * dims * (k ? k : 1));
    bert_embed_many(m->bert, idp, lp, (int)k, outs);
    /* store in the same order the texts were taken */
    size_t j = 0;
    for (size_t i = 0; i < n && j < k; i++) {
        void *v;
        if (!hm_get(pre_of(m), texts[i], lens[i], &v) || v) continue;
        float *copy = xmalloc(sizeof(float) * dims);
        memcpy(copy, outs + j * dims, sizeof(float) * dims);
        normalize_out(m, copy);
        hm_put(pre_of(m), texts[i], lens[i], copy);
        j++;
    }
    for (size_t i = 0; i < k; i++) vec_free(&ids[i]);
    free(ids);
    free(idp);
    free(lp);
    free(outs);
}

void embed_prefetch(LoadedModel *m, const char *const *texts, const size_t *lens, size_t n) {
    enum { TURN_TEXTS = 32 }; /* (~0.1 s of a small transformer on two cores) */
    size_t step = rows_threaded && m->bert ? TURN_TEXTS : n;
    for (size_t i = 0; i < n; i += step) {
        enter();
        prefetch_turn(m, texts + i, lens + i, n - i < step ? n - i : step);
        leave();
    }
}

void embed_prefetch_forget(LoadedModel *m, const char *const *texts, const size_t *lens, size_t n) {
    for (size_t i = 0; i < n && pre && pre_of(m)->len; i++) {
        void *v;
        if (hm_remove(pre_of(m), texts[i], lens[i], &v)) free(v);
    }
}

void embed_prefetch_clear(void) {
    if (!pre) return;
    for (size_t i = 0; i < npre; i++) {
        const HmEntry *e;
        for (size_t it = 0; hm_next(&pre[i], &it, &e);) free(e->value);
        hm_free(&pre[i]);
    }
    free(pre);
    pre = NULL;
}

const char *embed_with_prompt(const ModelInfo *info, const char *purpose, size_t purpose_len, const char *text,
                              size_t n, Arena *a, size_t *out_n) {
    size_t pl;
    const char *p = model_prompt(info, purpose, purpose_len, &pl);
    *out_n = n;
    if (!p || !pl) return text;
    char *s = arena_alloc_raw(a, pl + n + 1);
    memcpy(s, p, pl);
    if (n) memcpy(s + pl, text, n);
    s[pl + n] = 0;
    *out_n = pl + n;
    return s;
}

const char *embed_fingerprint(const ModelInfo *info) {
    size_t idx = (size_t)(info - known->m);
    enter();
    bool ok = fingerprints[idx][0] || model_fingerprint(info, fingerprints[idx]);
    leave();
    return ok ? fingerprints[idx] : "";
}

bool embed_model_matches(const char *name, const char *fp) {
    DbError ignored = {0};
    const ModelInfo *info = embed_model_info(name, &ignored, 0);
    return info && strcmp(embed_fingerprint(info), fp) == 0;
}

void embed_shutdown(void) {
    embed_prefetch_clear();
    embed_ahead_clear();
    for (size_t i = 0; known && i < known->n; i++) {
        LoadedModel *m = loaded[i];
        if (!m) continue;
        recent_free_gen(&m->recent[0]);
        recent_free_gen(&m->recent[1]);
        model_free(m);
    }
    free(loaded);
    loaded = NULL;
    free(fingerprints);
    fingerprints = NULL;
    pool_stop();
    models_free(known);
    known = NULL;
}
