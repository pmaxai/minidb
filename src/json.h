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
#include <stdint.h>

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
/* An object of tens of thousands of whole numbers, a tokenizer's
 * vocabulary, without a node for each member. */
typedef struct JId {
    const char *key; /* (not NUL-terminated) in the text, or in the arena if it had escapes */
    uint32_t len, id;
} JId;
typedef struct JIds {
    JId *v;
    size_t n;
} JIds;
/* The same, but the first non-empty object that is a member called `name`
 * and holds nothing but numbers 0 … 999,999,999 goes to ids, and its place
 * in the tree is J_NULL. The text must live as long as ids. */
JNode *json_parse_ids(Arena *a, const char *s, size_t n, const char *name, JIds *ids);
/* Member `key` of an object (first match), or NULL. */
const JNode *json_get(const JNode *obj, const char *key);
/* Typed lookups with a fallback when the member is missing or mistyped. */
double json_num(const JNode *obj, const char *key, double dflt);
const char *json_str(const JNode *obj, const char *key, const char *dflt);
bool json_bool(const JNode *obj, const char *key, bool dflt);

#endif
