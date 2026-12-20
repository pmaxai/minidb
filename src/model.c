/* Model discovery and minidb_models: see model.h. */
#include "model.h"

#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif

#include "json.h"
#include "safetensors.h"
#include "util.h"

static bool is_dir(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

/* MINIDB_MODELS, else models/ next to the program, else models/ in the
 * current folder (a copied program, e.g. a test of a build kept
 * elsewhere, run from the repository). */
char *models_dir(void) {
    const char *env = getenv("MINIDB_MODELS");
    if (env && *env) return xstrndup(env, strlen(env));
    char exe[PATH_MAX];
    ssize_t n = -1;
#ifdef __APPLE__
    uint32_t cap = sizeof exe;
    if (_NSGetExecutablePath(exe, &cap) == 0) n = (ssize_t)strlen(exe);
#else
    n = readlink("/proc/self/exe", exe, sizeof exe - 1);
#endif
    if (n <= 0) return xstrndup("models", 6);
    exe[n] = 0;
    char *slash = strrchr(exe, '/');
    if (slash) *slash = 0;
    size_t len = strlen(exe) + 8;
    char *out = xmalloc(len);
    snprintf(out, len, "%s/models", exe);
    if (!is_dir(out) && is_dir("models")) {
        free(out);
        return xstrndup("models", 6);
    }
    return out;
}

/* out = a/b; false if it does not fit (such paths are skipped). */
static bool join_path(char *out, size_t cap, const char *a, const char *b) {
    int n = snprintf(out, cap, "%s/%s", a, b);
    return n >= 0 && (size_t)n < cap;
}

static char *read_file(const char *dir, const char *name, size_t *len) {
    char path[PATH_MAX];
    if (!join_path(path, sizeof path, dir, name)) return NULL;
    return read_whole_file(path, len);
}

static const JNode *read_json(Arena *a, const char *dir, const char *name) {
    size_t n;
    char *text = read_file(dir, name, &n);
    if (!text) return NULL;
    JNode *root = json_parse(a, text, n, NULL);
    free(text);
    return root;
}

static bool has_arch(const JNode *config, const char *arch) {
    const JNode *archs = json_get(config, "architectures");
    for (size_t i = 0; archs && archs->type == J_ARR && i < archs->len; i++) {
        if (archs->items[i]->type == J_STR && strcmp(archs->items[i]->str, arch) == 0) return true;
    }
    return false;
}

/* The folder of the sentence-transformers pooling module, from modules.json. */
static void pooling_dir(Arena *a, const char *dir, char *out, size_t outlen) {
    if (!join_path(out, outlen, dir, "1_Pooling")) out[0] = 0;
    const JNode *mods = read_json(a, dir, "modules.json");
    for (size_t i = 0; mods && mods->type == J_ARR && i < mods->len; i++) {
        const char *type = json_str(mods->items[i], "type", "");
        const char *path = json_str(mods->items[i], "path", NULL);
        if (path && strstr(type, "Pooling") && !join_path(out, outlen, dir, path)) out[0] = 0;
    }
}

/* Fills kind, dims and max_tokens from the model's files; false if the
 * folder is not a model of a kind we support. */
static bool describe(ModelInfo *m) {
    Arena a;
    arena_init(&a, 16 * 1024);
    bool ok = false;
    const JNode *config = read_json(&a, m->dir, "config.json");
    if (config && (strcmp(json_str(config, "model_type", ""), "model2vec") == 0 || has_arch(config, "StaticModel"))) {
        char path[PATH_MAX], err[256];
        SafeTensors st;
        if (join_path(path, sizeof path, m->dir, "model.safetensors") && st_open(&st, path, err, sizeof err)) {
            const StTensor *t = st_find(&st, "embeddings");
            if (!t && st.n == 1) t = &st.t[0];
            if (t && t->ndim == 2) {
                m->kind = "static";
                m->dims = (int)t->shape[1];
                /* model2vec's encode() cuts texts at 512 tokens by default */
                m->max_tokens = 512;
                ok = true;
            }
            st_close(&st);
        }
    } else if (config && json_get(config, "num_hidden_layers") && json_get(config, "hidden_size")) {
        m->kind = "transformer";
        char pdir[PATH_MAX];
        pooling_dir(&a, m->dir, pdir, sizeof pdir);
        const JNode *pool = read_json(&a, pdir, "config.json");
        m->dims = (int)json_num(pool, "word_embedding_dimension", json_num(config, "hidden_size", 0));
        const JNode *sbert = read_json(&a, m->dir, "sentence_bert_config.json");
        double lim = json_num(config, "max_position_embeddings", 512);
        m->max_tokens = (int)json_num(sbert, "max_seq_length", lim);
        ok = m->dims > 0 && m->max_tokens > 0;
    }
    arena_free(&a);
    return ok;
}

/* "prompts" and "default_prompt_name" of config_sentence_transformers.json. */
static void read_prompts(ModelInfo *m) {
    Arena a;
    arena_init(&a, 4096);
    m->default_prompt = -1;
    const JNode *cfg = read_json(&a, m->dir, "config_sentence_transformers.json");
    const JNode *pr = cfg ? json_get(cfg, "prompts") : NULL;
    if (pr && pr->type == J_OBJ && pr->len) {
        m->prompt_names = xcalloc(pr->len, sizeof(char *));
        m->prompt_texts = xcalloc(pr->len, sizeof(char *));
        m->prompt_lens = xcalloc(pr->len, sizeof(size_t));
        const char *def = json_str(cfg, "default_prompt_name", NULL);
        for (size_t i = 0; i < pr->len; i++) {
            if (pr->items[i]->type != J_STR) continue;
            int k = m->nprompts++;
            m->prompt_names[k] = xstrndup(pr->keys[i], pr->key_lens[i]);
            m->prompt_texts[k] = xstrndup(pr->items[i]->str, pr->items[i]->len);
            m->prompt_lens[k] = pr->items[i]->len;
            if (def && strcmp(def, m->prompt_names[k]) == 0) m->default_prompt = k;
        }
    }
    arena_free(&a);
}

const char *model_prompt(const ModelInfo *m, const char *purpose, size_t purpose_len, size_t *len) {
    int k = -1;
    if (!purpose) {
        k = m->default_prompt;
    } else {
        for (int i = 0; i < m->nprompts && k < 0; i++) {
            if (strlen(m->prompt_names[i]) == purpose_len && memcmp(m->prompt_names[i], purpose, purpose_len) == 0) k = i;
        }
    }
    if (k < 0) return NULL;
    *len = m->prompt_lens[k];
    return m->prompt_texts[k];
}

static int by_name(const void *x, const void *y) {
    return strcmp(((const ModelInfo *)x)->name, ((const ModelInfo *)y)->name);
}

ModelList *models_scan(void) {
    ModelList *l = xcalloc(1, sizeof *l);
    char *root = models_dir();
    DIR *d = opendir(root);
    size_t cap = 0;
    struct dirent *de;
    while (d && (de = readdir(d))) {
        if (de->d_name[0] == '.') continue;
        char dir[PATH_MAX], weights[PATH_MAX];
        struct stat sb;
        if (!join_path(dir, sizeof dir, root, de->d_name) ||
            !join_path(weights, sizeof weights, dir, "model.safetensors") || stat(weights, &sb) != 0 || !S_ISREG(sb.st_mode)) continue;
        ModelInfo m = {0};
        m.name = xstrndup(de->d_name, strlen(de->d_name));
        m.dir = xstrndup(dir, strlen(dir));
        if (!describe(&m)) {
            free(m.name);
            free(m.dir);
            continue;
        }
        read_prompts(&m);
        if (l->n == cap) {
            cap = cap ? cap * 2 : 4;
            l->m = xrealloc(l->m, cap * sizeof *l->m);
        }
        l->m[l->n++] = m;
    }
    if (d) closedir(d);
    free(root);
    if (l->n) qsort(l->m, l->n, sizeof *l->m, by_name);
    /* SPEC: minilm is the default model; else the first one by name */
    ModelInfo *def = NULL;
    for (size_t i = 0; i < l->n; i++) {
        if (strcmp(l->m[i].name, "minilm") == 0) def = &l->m[i];
    }
    if (!def && l->n) def = &l->m[0];
    if (def) def->is_default = true;
    return l;
}

void models_free(ModelList *l) {
    if (!l) return;
    for (size_t i = 0; i < l->n; i++) {
        free(l->m[i].name);
        free(l->m[i].dir);
        for (int k = 0; k < l->m[i].nprompts; k++) {
            free(l->m[i].prompt_names[k]);
            free(l->m[i].prompt_texts[k]);
        }
        free(l->m[i].prompt_names);
        free(l->m[i].prompt_texts);
        free(l->m[i].prompt_lens);
    }
    free(l->m);
    free(l);
}

const ModelInfo *models_find(const ModelList *l, const char *name) {
    for (size_t i = 0; i < l->n; i++) {
        if (strcmp(l->m[i].name, name) == 0) return &l->m[i];
    }
    return NULL;
}

static inline uint64_t rotl64(uint64_t x, int r) { return x << r | x >> (64 - r); }

/* Four independent multiply-rotate lanes over 8-byte words (fast enough to
 * read the weights at memory speed), then the tail and the length. */
static uint64_t weights_hash(const uint8_t *p, size_t n) {
    const uint64_t P1 = 0x9E3779B185EBCA87ull, P2 = 0xC2B2AE3D27D4EB4Full;
    uint64_t h[4] = {P1 + P2, P2, 0, (uint64_t)0 - P1};
    size_t i = 0;
    for (; i + 32 <= n; i += 32) {
        for (int k = 0; k < 4; k++) {
            uint64_t w;
            memcpy(&w, p + i + 8 * (size_t)k, 8);
            h[k] = rotl64(h[k] + w * P2, 31) * P1;
        }
    }
    uint64_t r = rotl64(h[0], 1) + rotl64(h[1], 7) + rotl64(h[2], 12) + rotl64(h[3], 18);
    for (; i < n; i++) r = (r ^ p[i]) * P1;
    r ^= (uint64_t)n;
    r ^= r >> 33;
    r *= P2;
    r ^= r >> 29;
    return r;
}

bool model_fingerprint(const ModelInfo *m, char out[17]) {
    char path[PATH_MAX];
    if (!join_path(path, sizeof path, m->dir, "model.safetensors")) return false;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    struct stat sb;
    if (fstat(fd, &sb) != 0) {
        close(fd);
        return false;
    }
    size_t n = (size_t)sb.st_size;
    void *map = n ? mmap(NULL, n, PROT_READ, MAP_PRIVATE, fd, 0) : NULL;
    close(fd);
    if (map == MAP_FAILED) return false;
    uint64_t h = weights_hash(map, n);
    if (map) munmap(map, n);
    snprintf(out, 17, "%016llx", (unsigned long long)h);
    return true;
}

Table *models_table(void) {
    Table *t = table_new("minidb_models");
    table_add_column(t, "name", "TEXT");
    table_add_column(t, "kind", "TEXT");
    table_add_column(t, "dims", "INTEGER");
    table_add_column(t, "max_tokens", "INTEGER");
    table_add_column(t, "fingerprint", "TEXT");
    table_add_column(t, "is_default", "INTEGER");
    ModelList *l = models_scan();
    for (size_t i = 0; i < l->n; i++) {
        const ModelInfo *m = &l->m[i];
        char fp[17];
        Value vals[6] = {v_text(m->name, (uint32_t)strlen(m->name)),
                         v_text(m->kind, (uint32_t)strlen(m->kind)),
                         v_int(m->dims),
                         v_int(m->max_tokens),
                         model_fingerprint(m, fp) ? v_text(fp, 16) : v_null(),
                         v_int(m->is_default)};
        table_insert(t, vals);
    }
    models_free(l);
    return t;
}
