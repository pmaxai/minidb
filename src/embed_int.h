/* What embed.c lends to embed_ahead.c, which makes the vectors of several
 * statements' texts in one batch: the parts of embed_text for a
 * transformer model, one by one. */
#ifndef MINIDB_EMBED_INT_H
#define MINIDB_EMBED_INT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "bert.h"
#include "embed.h"
#include "tokenizer.h"

/* The encoder of a transformer model, NULL for other kinds. */
const Bert *embed_bert(const LoadedModel *m);
/* The model's place among the models (below embed_models()), and its
 * vectors' size. */
size_t embed_model_index(const LoadedModel *m);
size_t embed_info_index(const ModelInfo *info);
size_t embed_models(void);
size_t embed_dims(const LoadedModel *m);
/* Texts longer than this are not kept among the recent results. */
size_t embed_recent_max(void);
/* The token ids the encoder gets for text (specials included, cut to the
 * model's limit), appended to ids. */
void embed_ids(LoadedModel *m, const char *text, size_t n, IdVec *ids);
/* The encoder's vector as embed_text gives it. */
void embed_finish(LoadedModel *m, float *vec);
/* Is the text's vector among the recent results of info's model (false
 * for a model that is not loaded)? */
bool embed_recent_has(const ModelInfo *info, const char *text, size_t n);
/* The recent results of the n texts: have[i] says whether text i was
 * there, and its vector is then at vecs + i × dims. */
void embed_recent_find(LoadedModel *m, char *const *texts, const size_t *lens, size_t n, float *vecs, bool *have);
/* Keeps the vectors of the texts whose skip[i] is false as recent results. */
void embed_recent_keep(LoadedModel *m, char *const *texts, const size_t *lens, size_t n, const float *vecs, const bool *skip);

#endif
