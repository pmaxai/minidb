/* A small JSON reader for model files (config.json, tokenizer.json, the
 * safetensors header). Parses the whole text into a tree.
 *
 * Ownership: every node, key and string lives in the arena passed to
 * json_parse; nothing is freed individually. Strings are NUL-terminated
 * UTF-8 (escapes decoded; \u0000 is kept, so use `len`). */
#ifndef MINIDB_JSON_H
#define MINIDB_JSON_H

#include <stdbool.h>
#include <stddef.h>

#include "arena.h"

typedef enum { J_NULL, J_BOOL, J_NUM, J_STR, J_ARR, J_OBJ } JType;

typedef struct JNode JNode;
struct JNode {
    JType type;
    bool b;          /* J_BOOL */
    double num;      /* J_NUM */
    const char *raw; /* J_NUM: the number as written (not NUL-terminated), raw_len bytes */
    size_t raw_len;
    char *str;       /* J_STR */
    size_t len;      /* J_STR: bytes; J_ARR/J_OBJ: number of items */
    JNode **items;   /* J_ARR, J_OBJ: values in source order */
    char **keys;     /* J_OBJ: keys, parallel to items */
    size_t *key_lens;
};

/* The tree, or NULL with *err_off = byte offset of the problem. Nesting
 * deeper than 200 levels is refused. */
JNode *json_parse(Arena *a, const char *s, size_t n, size_t *err_off);
/* Member `key` of an object (first match), or NULL. */
const JNode *json_get(const JNode *obj, const char *key);
/* Typed lookups with a fallback when the member is missing or mistyped. */
double json_num(const JNode *obj, const char *key, double dflt);
const char *json_str(const JNode *obj, const char *key, const char *dflt);
bool json_bool(const JNode *obj, const char *key, bool dflt);

#endif
