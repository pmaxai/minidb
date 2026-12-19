/* BERT-type transformer encoder (stage 7 "transformer" kind): token,
 * position and type embeddings, N layers of multi-head self-attention and
 * a GELU feed-forward block with post-LayerNorm, then pooling (mean, CLS
 * or max, from the sentence-transformers pooling config). Sizes come from
 * config.json, weights from model.safetensors (F32/F16/BF16 → f32).
 *
 * Ownership: bert_load returns a malloc'd Bert owning all weights;
 * bert_free releases it. bert_embed writes into caller memory. */
#ifndef MINIDB_BERT_H
#define MINIDB_BERT_H

#include <stddef.h>
#include <stdint.h>

#include "json.h"

typedef struct Bert Bert;

typedef enum { POOL_MEAN, POOL_CLS, POOL_MAX } BertPooling;

/* config: the parsed config.json. NULL with a message on failure. */
Bert *bert_load(const char *dir, const JNode *config, BertPooling pooling, char *err, size_t errlen);
void bert_free(Bert *b);
/* Stops the helper thread (if started); call once at exit. */
void bert_shutdown(void);
int bert_hidden(const Bert *b);
int bert_max_positions(const Bert *b);
/* Pooled (not normalized) vector of n token ids (specials included). */
void bert_embed(const Bert *b, const int32_t *ids, int n, float *out);
/* n texts (ids[i], lens[i]) at once, in batches of ~512 rows
 * (MINIDB_EMBED_BATCH_ROWS) spread over the main thread and the helper
 * threads; pooled vector i goes to outs + i × hidden (the same as
 * bert_embed's). Weights used in place from the file mapping are copied
 * first (once). */
void bert_embed_many(Bert *b, const int32_t *const *ids, const int *lens, int n, float *outs);

#endif
