/* One value of a JSON text without a tree of the rest: json_extract(x,
 * '$.a.b'), x ->> 'a', json_valid(x). The whole text is still checked, in
 * one pass that keeps nothing. Texts and paths that are not plain (JSON5,
 * escapes in a key that might be the one, [#-1], anything malformed) are
 * left to the parser (jsonv.h), which knows what each means. */
#ifndef MINIDB_JSONSKIM_H
#define MINIDB_JSONSKIM_H

#include "jsonv.h"

typedef struct SkimStep {
    const char *key; /* a member's name, or (NULL) */
    size_t n;        /* … an element's index */
} SkimStep;
enum { SKIM_STEPS = 16 };

/* The steps of a path; -1: not a plain one. */
int json_skim_path(const char *path, size_t n, SkimStep *step);

typedef enum { SKIM_FOUND, SKIM_NONE, SKIM_UNSURE } SkimRc;
/* The value at the steps: a number, text or word as jv_parse makes it; of an
 * array or object only its type, and s, n: its text. */
SkimRc json_skim(const char *s, size_t n, const SkimStep *step, int nsteps, Jv *out);

#endif
