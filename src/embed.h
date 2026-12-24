/* Area `embed`: turning text into vectors with the built-in models (SPEC
 * stage 7). Models are found by model.c, loaded on first use and kept for
 * the rest of the process.
 *
 * Kinds: "static" (model2vec: mean of the stored vectors of the text's
 * word pieces, then normalized if config.json says so). "transformer"
 * (BERT encoder, bert.c; F32 weights used in place from the mmap).
 *
 * Ownership: loaded models belong to this module; embed_shutdown frees
 * them (called by db_close). Vectors are written into caller memory. */
#ifndef MINIDB_EMBED_H
#define MINIDB_EMBED_H

#include <stdbool.h>
#include <stddef.h>

#include "error.h"
#include "model.h"

typedef struct LoadedModel LoadedModel;

/* The model's description (NULL name = default model), or NULL with
 * no_such_model set in err. Valid until embed_shutdown. */
const ModelInfo *embed_model_info(const char *name, DbError *err, uint32_t off);
/* Loads the model if needed; NULL with err set if it can't be used. */
LoadedModel *embed_load(const ModelInfo *info, DbError *err, uint32_t off);
/* Writes info->dims floats for text into out. */
bool embed_text(LoadedModel *m, const char *text, size_t n, float *out, DbError *err, uint32_t off);
/* text with the model's prompt for purpose (NULL: its default prompt) in
 * front, as sentence-transformers does (config_sentence_transformers.json
 * "prompts"); text itself if there is none. The copy lives in a. */
const char *embed_with_prompt(const ModelInfo *info, const char *purpose, size_t purpose_len, const char *text,
                              size_t n, Arena *a, size_t *out_n);
/* Computes the vectors of n texts at once (transformer models: spread
 * over the cores) and keeps them until embed_prefetch_clear, so that
 * embed_text of the same text copies them. Texts are copied. */
void embed_prefetch(LoadedModel *m, const char *const *texts, const size_t *lens, size_t n);
/* Forgets all prefetched vectors (call at the end of the statement). */
void embed_prefetch_clear(void);
/* Forgets the prefetched vectors of these texts (a streaming SELECT's
 * batch, done with them). */
void embed_prefetch_forget(LoadedModel *m, const char *const *texts, const size_t *lens, size_t n);
/* The model if it is loaded already, else NULL (loads nothing). */
LoadedModel *embed_loaded(const ModelInfo *info);
/* The model's weights fingerprint, computed once per process. */
const char *embed_fingerprint(const ModelInfo *info);
/* Is the model `name` present with weights fingerprint fp? */
bool embed_model_matches(const char *name, const char *fp);
void embed_shutdown(void);

#endif
