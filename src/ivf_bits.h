/* 1-bit codes of an ivf index's members (method ivf_est): for each row the
 * signs of its difference e = x − c to its list's centroid, and four
 * numbers. With s = the signs as ±1 and l1 = Σ|e_i|,
 *
 *   q·e ≈ e·c + (|e|² / l1) · (s·q − s·c)
 *
 * which has no bias, and an error of about
 * |q − c| · |e| · √(1 − ip²) / (ip·√(dims − 1)), ip = l1 / (|e|·√dims),
 * as if the signs were taken in a random direction (RaBitQ; embeddings
 * need no random rotation first, ivf_est.c measures the error at the
 * build). So a row of 384 dimensions is judged from one cache line, well
 * enough to drop all but about one in a hundred.
 *
 * A row's code: ⌈dims / 64⌉ words of signs, then BitNum. */
#ifndef MINIDB_IVF_BITS_H
#define MINIDB_IVF_BITS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "arena.h"

/* Half the squared distance is about
 *   (|q|² / 2 − q·c) + b − a · (s·q), give or take err · |q − c|. */
typedef struct BitNum {
    float a, b, err;
    float ones; /* signs that are + */
} BitNum;

/* Bytes per row; 0: too few dimensions for the estimate. */
size_t bits_stride(uint32_t dims);
/* The code of x in the list with centroid c. */
void bits_code(const float *x, const float *c, uint32_t dims, void *out);

/* A query: q in 4 bits per dimension, one plane per bit. */
typedef struct BitQuery {
    uint32_t words;
    size_t stride;
    uint64_t *plane;  /* 4 × ⌈words / 8⌉ · 8, aligned to 64 */
    float step, zero; /* s·q = step · (2·u − 15·ones) + zero */
    float round2;     /* what the rounding of q adds to |q − c|² in the error */
} BitQuery;
void bits_query(BitQuery *b, const float *q, uint32_t dims, Arena *a);

/* Which of the n rows at codes may be within lim (half a squared
 * distance): base = |q|² / 2 − q·c, slack = how many errors to allow ·
 * |q − c|. Their numbers go to out (room for n); returns how many. */
uint32_t bits_scan(const BitQuery *b, const uint8_t *codes, uint32_t n, float base, float slack, float lim,
                   uint32_t *out);
/* The estimate of half the squared distance of one row (base as above). */
float bits_estimate(const BitQuery *b, const uint8_t *code, float base, float *err);

#endif
