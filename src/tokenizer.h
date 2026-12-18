/* Tokenizers for text models, built from a model's tokenizer.json (the
 * Hugging Face `tokenizers` format). Supported now: model type WordPiece
 * with the BertNormalizer (clean text, CJK spacing, accent stripping,
 * lowercasing; each switch read from the file) and the BertPreTokenizer.
 * Other model types (BPE, Unigram) fail to load with a clear message, so
 * they can be added later as new kinds without touching the callers.
 *
 * Ownership: tokenizer_load returns a malloc'd Tokenizer that owns its
 * vocabulary; free it with tokenizer_free. Ids go into a caller's IdVec. */
#ifndef MINIDB_TOKENIZER_H
#define MINIDB_TOKENIZER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "util.h"

typedef VEC(int32_t) IdVec;
typedef struct Tokenizer Tokenizer;

/* Reads DIR/tokenizer.json; NULL with a message in err on failure. */
Tokenizer *tokenizer_load(const char *dir, char *err, size_t errlen);
void tokenizer_free(Tokenizer *t);
/* Appends the ids of text (no special tokens added) to ids, stopping once
 * `max` ids were appended (0 = no limit). */
void tokenizer_encode(const Tokenizer *t, const char *text, size_t n, IdVec *ids, size_t max);
/* Id of a token string (e.g. "[CLS]"), or -1. */
int32_t tokenizer_id(const Tokenizer *t, const char *tok);
int32_t tokenizer_unk(const Tokenizer *t);
size_t tokenizer_vocab_size(const Tokenizer *t);
/* Median length of the vocabulary's tokens in characters, rounded down
 * (as int(numpy.median(...)) in model2vec). */
size_t tokenizer_median_chars(const Tokenizer *t);
/* Special tokens the post-processor puts around a single text (e.g.
 * [CLS] … [SEP]); at most 4 on each side. */
void tokenizer_specials(const Tokenizer *t, const int32_t **before, int *nb, const int32_t **after, int *na);

#endif
