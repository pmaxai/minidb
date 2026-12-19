/* Tokenizers of the keyword search (stage 8, SQLite FTS5 compatible):
 * "unicode61" (words; case and, by default, accents ignored) and
 * "trigram" (every three characters in a row). Kinds live in a small
 * table in fts_tokenize.c, so language-specific tokenizers can be added
 * next to them.
 *
 * Ownership: fts_tokenizer_new returns a malloc'd tokenizer freed with
 * fts_tokenizer_free. Token text passed to the callback lives in a buffer
 * of the tokenizer call and is valid only during that callback. */
#ifndef MINIDB_FTS_TOKENIZE_H
#define MINIDB_FTS_TOKENIZE_H

#include <stddef.h>
#include <stdint.h>

typedef struct FtsTokenizer FtsTokenizer;

/* One token: folded text (UTF-8, not NUL-terminated) and the byte range
 * [start, end) of the input it came from. Return nonzero to stop. */
typedef int (*FtsTokenFn)(void *ctx, const char *tok, size_t len, size_t start, size_t end);

/* argv[0] is the tokenizer name, the rest option/value pairs, as in
 * tokenize = 'unicode61 remove_diacritics 2'. Returns NULL with a
 * message in err: unknown name (*unknown_name set to 1, for
 * no_such_tokenizer) or bad options. */
FtsTokenizer *fts_tokenizer_new(const char *const *argv, int argc, int *unknown_name, char *err, size_t errlen);
void fts_tokenizer_free(FtsTokenizer *t);

/* Calls fn for every token of text[0..len) in order. Returns the first
 * nonzero callback result, else 0. */
int fts_tokenize(const FtsTokenizer *t, const char *text, size_t len, void *ctx, FtsTokenFn fn);

/* Comma-separated list of the tokenizer names, for hints. */
const char *fts_tokenizer_names(void);

/* unicode61's folding of one code point (lowercase; remove_diacritics
 * 0, 1 or 2). Exposed for tests. */
uint32_t fts_fold(uint32_t cp, int remove_diacritics);

/* Generated tables (src/fts_unicode_data.c, tools/gen_fts_unicode.py). */
typedef struct FtsRange { uint32_t lo, hi; } FtsRange;
typedef struct FtsPair { uint32_t from, to; } FtsPair;
typedef struct FtsDia { uint32_t cp; char letter; uint8_t complex; } FtsDia;
extern const FtsRange fts_token_ranges[];
extern const size_t fts_token_range_count;
extern const FtsPair fts_fold_map[];
extern const size_t fts_fold_map_count;
extern const FtsDia fts_dia[];
extern const size_t fts_dia_count;
extern const uint32_t fts_dia_mask[2];

#endif
