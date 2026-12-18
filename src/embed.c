/* Text → vector with the built-in models: see embed.h. */
#include "embed.h"

#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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
};

static ModelList *known;
static LoadedModel **loaded; /* parallel to known->m */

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
    if (strcmp(info->kind, "static") != 0) {
        db_error(err, "internal_error", off, "model %s (%s) can't compute vectors yet", info->name, info->kind);
        db_error_hint(err, "use a static model, e.g. embed(text, 'potion')");
        return NULL;
    }
    LoadedModel *m = xcalloc(1, sizeof *m);
    m->info = info;
    char msg[256];
    m->tok = tokenizer_load(info->dir, msg, sizeof msg);
    if (!m->tok) {
        db_error(err, "internal_error", off, "cannot load model %s: %s", info->name, msg);
        free(m);
        return NULL;
    }
    if (!load_static(m, err, off)) {
        tokenizer_free(m->tok);
        free(m->emb);
        free(m);
        return NULL;
    }
    loaded[idx] = m;
    return m;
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
        const float *row = m->emb + (size_t)id * (size_t)dims;
        for (int d = 0; d < dims; d++) acc[d] += row[d];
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

bool embed_text(LoadedModel *m, const char *text, size_t n, float *out, DbError *err, uint32_t off) {
    (void)err;
    (void)off;
    return embed_static(m, text, n, out);
}

void embed_shutdown(void) {
    for (size_t i = 0; known && i < known->n; i++) {
        LoadedModel *m = loaded[i];
        if (!m) continue;
        tokenizer_free(m->tok);
        free(m->emb);
        free(m);
    }
    free(loaded);
    loaded = NULL;
    models_free(known);
    known = NULL;
}
