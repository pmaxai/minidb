/* Area `embed`: turning text into vectors with the built-in models (SPEC
 * stage 7). Models are found by model.c, loaded on first use and kept for
 * the rest of the process.
 *
 * Kinds: "static" (model2vec: mean of the stored vectors of the text's
 * word pieces, then normalized if config.json says so). "transformer"
 * (BERT encoder) is not computed yet and gives an error.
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
void embed_shutdown(void);

#endif
