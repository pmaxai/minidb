/* Text models (SPEC stage 7): discovery of the models folder and what each
 * model's files say about it. A model is a subfolder of the models folder
 * (MINIDB_MODELS, else models/ next to the program) that holds a
 * model.safetensors; its name is the folder name. Everything else (kind,
 * dims, token limit) comes from its files, never from its name.
 *
 * Ownership: models_scan returns a malloc'd ModelList the caller frees with
 * models_free; strings inside belong to it. */
#ifndef MINIDB_MODEL_H
#define MINIDB_MODEL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "catalog.h"

typedef struct ModelInfo {
    char *name;
    char *dir;          /* full path of the model folder */
    const char *kind;   /* "transformer" or "static" (static strings) */
    int dims;
    int max_tokens;
    bool is_default;
    /* config_sentence_transformers.json "prompts": text put before the
     * input for a purpose (embed(text, model, purpose)); default_prompt =
     * the one of "default_prompt_name", used without a purpose. All
     * malloc'd, owned by the ModelList; NULL = none. */
    char **prompt_names, **prompt_texts;
    size_t *prompt_lens;
    int nprompts;
    int default_prompt; /* index into the prompts, -1 = none */
} ModelInfo;

/* The prompt for purpose (NULL purpose: the default prompt), *len bytes;
 * NULL if the model defines none. */
const char *model_prompt(const ModelInfo *m, const char *purpose, size_t purpose_len, size_t *len);

typedef struct ModelList {
    ModelInfo *m;
    size_t n;
} ModelList;

/* The models folder (malloc'd). */
char *models_dir(void);
/* All usable models, sorted by name. */
ModelList *models_scan(void);
void models_free(ModelList *l);
const ModelInfo *models_find(const ModelList *l, const char *name);
/* 64-bit checksum of the model's weights file as 16 hex digits plus NUL;
 * false if the file can't be read. */
bool model_fingerprint(const ModelInfo *m, char out[17]);
/* Rows of the minidb_models system table. */
Table *models_table(void);

#endif
