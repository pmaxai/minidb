/* Vector values: parsing from JSON text, formatting, and the reference
 * (scalar, 64-bit) distance functions. Faster distance methods will live
 * behind the `distance` area interface.
 *
 * Ownership: parsed vectors are allocated in the given arena. */
#ifndef MINIDB_VECTOR_H
#define MINIDB_VECTOR_H

#include "arena.h"
#include "error.h"
#include "strbuf.h"
#include "value.h"

/* Parses "[1, 2.5, -3]" into a VT_VECTOR. Returns false (with err set at
 * offset off) if the text is not a JSON array of numbers. */
bool vector_from_json(Arena *a, const char *s, size_t n, Value *out, DbError *err, uint32_t off);
/* Appends the shortest JSON form, e.g. [0.1,2,-3.5]. */
void vector_to_json(StrBuf *sb, const float *v, uint32_t n);
double vec_dot_f64(const float *a, const float *b, uint32_t n);
double vec_l2_f64(const float *a, const float *b, uint32_t n);
/* 1 - cosine similarity; returns false if either vector is all zeros. */
bool vec_cosine_f64(const float *a, const float *b, uint32_t n, double *out);

#endif
