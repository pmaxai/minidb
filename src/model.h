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
} ModelInfo;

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
