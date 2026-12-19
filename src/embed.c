/* Text → vector with the built-in models: see embed.h. */
#include "embed.h"

#if defined(__x86_64__) || defined(__i386__)
#include <immintrin.h>
#endif

#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bert.h"
#include "hashmap.h"
#include "json.h"
#include "safetensors.h"
#include "strbuf.h"
#include "textutil.h"
#include "tokenizer.h"
#include "util.h"

struct LoadedModel {
    const ModelInfo *info;
    Tokenizer *tok;
    float *emb;          /* static: rows × dims */
    size_t rows;
    bool normalize;
    size_t cut_chars;    /* static: text cut to this many characters first */
    Bert *bert;          /* transformer */
    HashMap pre;         /* embed_prefetch: text → malloc'd vector */
};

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

const ModelInfo *embed_model_info(const char *name, DbError *err, uint32_t off) {
    if (!known) {
        known = models_scan();
        loaded = xcalloc(known->n ? known->n : 1, sizeof *loaded);
        fingerprints = xcalloc(known->n ? known->n : 1, sizeof *fingerprints);
    }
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
    SafeTensors st;
    if (pn < 0 || (size_t)pn >= sizeof path || !st_open(&st, path, msg, sizeof msg)) {
        return db_error(err, "internal_error", off, "cannot load model %s: %s", info->name, msg);
    }
    const StTensor *t = st_find(&st, "embeddings");
    if (!t && st.n == 1) t = &st.t[0];
    bool ok = t && t->ndim == 2 && t->shape[1] == info->dims;
    if (ok) {
        m->rows = (size_t)t->shape[0];
        m->emb = xmalloc((size_t)t->count * sizeof(float));
        ok = st_to_f32(t, m->emb);
    }
    st_close(&st);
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
    /* model2vec cuts the text to max_length × median token length
     * characters before tokenizing */
    m->cut_chars = (size_t)info->max_tokens * tokenizer_median_chars(m->tok);
    return true;
}

LoadedModel *embed_load(const ModelInfo *info, DbError *err, uint32_t off) {
    size_t idx = (size_t)(info - known->m);
    if (loaded[idx]) return loaded[idx];
    LoadedModel *m = xcalloc(1, sizeof *m);
    m->info = info;
    char msg[256];
    m->tok = tokenizer_load(info->dir, msg, sizeof msg);
    if (!m->tok) {
        db_error(err, "internal_error", off, "cannot load model %s: %s", info->name, msg);
        free(m);
        return NULL;
    }
    bool is_static = strcmp(info->kind, "static") == 0;
    if (!(is_static ? load_static(m, err, off) : load_transformer(m, err, off))) {
        tokenizer_free(m->tok);
        free(m->emb);
        bert_free(m->bert);
        free(m);
        return NULL;
    }
    loaded[idx] = m;
    return m;
}

/* acc[d] += row[d] for d < dims, in doubles (each sum keeps its order:
 * the AVX2 version gives the same doubles). */
static void add_row_scalar(double *acc, const float *row, int dims) {
    for (int d = 0; d < dims; d++) acc[d] += row[d];
}

#if defined(__x86_64__) || defined(__i386__)
__attribute__((target("avx2"))) static void add_row_avx2(double *acc, const float *row, int dims) {
    int d = 0;
    for (; d + 8 <= dims; d += 8) {
        __m256 v = _mm256_loadu_ps(row + d);
        _mm256_storeu_pd(acc + d, _mm256_add_pd(_mm256_loadu_pd(acc + d), _mm256_cvtps_pd(_mm256_castps256_ps128(v))));
        _mm256_storeu_pd(acc + d + 4,
                         _mm256_add_pd(_mm256_loadu_pd(acc + d + 4), _mm256_cvtps_pd(_mm256_extractf128_ps(v, 1))));
    }
    add_row_scalar(acc + d, row + d, dims - d);
}
#endif

static void add_row(double *acc, const float *row, int dims) {
#if defined(__x86_64__) || defined(__i386__)
    static int avx2 = -1;
    if (avx2 < 0) avx2 = __builtin_cpu_supports("avx2");
    if (avx2) {
        add_row_avx2(acc, row, dims);
        return;
    }
#endif
    add_row_scalar(acc, row, dims);
}

static bool embed_static(LoadedModel *m, const char *text, size_t n, float *out) {
    int dims = m->info->dims;
    size_t cut = utf8_offset(text, n, m->cut_chars);
    IdVec ids = {0};
    tokenizer_encode(m->tok, text, cut, &ids, 0);
    double *acc = xcalloc((size_t)dims, sizeof(double));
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
        acc[d] = used ? acc[d] / (double)used : 0;
        norm += acc[d] * acc[d];
    }
    norm = sqrt(norm);
    for (int d = 0; d < dims; d++) out[d] = (float)(m->normalize && norm > 0 ? acc[d] / norm : acc[d]);
    free(acc);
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

bool embed_text(LoadedModel *m, const char *text, size_t n, float *out, DbError *err, uint32_t off) {
    (void)err;
    (void)off;
    void *pre;
    if (m->pre.len && hm_get(&m->pre, text, n, &pre) && pre) {
        memcpy(out, pre, sizeof(float) * (size_t)m->info->dims);
        return true;
    }
    if (m->bert) embed_transformer(m, text, n, out);
    else embed_static(m, text, n, out);
    return true;
}

void embed_prefetch(LoadedModel *m, const char *const *texts, const size_t *lens, size_t n) {
    if (!m->bert || n < 2 || n > INT32_MAX) return;
    if (!m->pre.slots) hm_init(&m->pre, false);
    IdVec *ids = xcalloc(n, sizeof *ids);
    const int32_t **idp = xcalloc(n, sizeof *idp);
    int *lp = xcalloc(n, sizeof *lp);
    size_t k = 0;
    for (size_t i = 0; i < n; i++) {
        void *seen;
        if (hm_get(&m->pre, texts[i], lens[i], &seen)) continue;
        hm_put(&m->pre, texts[i], lens[i], NULL); /* placeholder: no duplicate work */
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
        if (!hm_get(&m->pre, texts[i], lens[i], &v) || v) continue;
        float *copy = xmalloc(sizeof(float) * dims);
        memcpy(copy, outs + j * dims, sizeof(float) * dims);
        normalize_out(m, copy);
        hm_put(&m->pre, texts[i], lens[i], copy);
        j++;
    }
    for (size_t i = 0; i < k; i++) vec_free(&ids[i]);
    free(ids);
    free(idp);
    free(lp);
    free(outs);
}

static void prefetch_clear(LoadedModel *m) {
    const HmEntry *e;
    for (size_t it = 0; hm_next(&m->pre, &it, &e);) free(e->value);
    hm_free(&m->pre);
    memset(&m->pre, 0, sizeof m->pre);
}

void embed_prefetch_clear(void) {
    for (size_t i = 0; known && i < known->n; i++) {
        if (loaded[i] && loaded[i]->pre.slots) prefetch_clear(loaded[i]);
    }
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
    if (!fingerprints[idx][0] && !model_fingerprint(info, fingerprints[idx])) return "";
    return fingerprints[idx];
}

bool embed_model_matches(const char *name, const char *fp) {
    DbError ignored = {0};
    const ModelInfo *info = embed_model_info(name, &ignored, 0);
    return info && strcmp(embed_fingerprint(info), fp) == 0;
}

void embed_shutdown(void) {
    for (size_t i = 0; known && i < known->n; i++) {
        LoadedModel *m = loaded[i];
        if (!m) continue;
        if (m->pre.slots) prefetch_clear(m);
        tokenizer_free(m->tok);
        free(m->emb);
        bert_free(m->bert);
        free(m);
    }
    free(loaded);
    loaded = NULL;
    free(fingerprints);
    fingerprints = NULL;
    bert_shutdown();
    models_free(known);
    known = NULL;
}
