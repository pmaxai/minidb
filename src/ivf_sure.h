/* What the short codes of an ivf index (ivf_bits.h) say for certain about a
 * row's distance, for an exact search in the database file (ivf_file.c).
 *
 * With e = x − c and w = q − c (q the query, c the list's centroid) half the
 * squared distance is |w|² / 2 + |e|² / 2 − e·w. The code of e stands for a
 * vector v at the angle θ from e; |e| and θ are stored, v·w is worked out. If
 * v̂·w = s, then ê·w is at most s cos θ + √(|w|² − s²) sin θ (w's part across
 * v̂ could point right along e's), and |w| at the most. For 3 bits a
 * dimension θ is about 11 degrees: the distance is known up to
 * ± 0.2 |e| |w|, where list and radius alone leave ± |e| |w|. */
#ifndef MINIDB_IVF_SURE_H
#define MINIDB_IVF_SURE_H

#include "ivf_bits.h"

typedef struct SureQuery {
    uint32_t dims, words;
    size_t stride, stride2;
    uint64_t *planes; /* aligned to 64: 8 planes of the query per word of 64 dimensions */
    float step, zero; /* v·q = step · (u − 127.5 · ones) + zero, */
    float zero1;      /* … by the first code 2 · step · (u − 127.5 · ones) + zero1 */
    double lost;      /* the distance from the rounded query to q */
    double qq;        /* |q|² */
} SureQuery;

/* q as in bits_query. */
void sure_query(SureQuery *s, const float *q, uint32_t dims, Arena *a);
/* Half the squared distances of the n rows with these codes, which are r[i]
 * from their centroid: about est, at least low and (if it is not NULL) at most
 * high; by the first code alone if
 * codes2 is NULL (θ is about 37 degrees then). base = |q|² / 2 − q·m, w2 =
 * |q − m|², mm = |m|² (m = the centroid from where q is measured, too). */
void sure_rows(const SureQuery *s, const uint8_t *codes, const uint8_t *codes2, const float *r, uint32_t n, double base, double w2,
               double mm, float *est, float *low, float *high);
/* For tests: how many kernels this processor has (the last is used), and what
 * one of them gives: Σ of the numbers of each row's code (0 to 7, or the
 * signs) times the query's (0 to 255). */
uint32_t sure_kernels(void);
void sure_sums(uint32_t kernel, const SureQuery *s, const uint8_t *codes, const uint8_t *codes2, uint32_t n, uint32_t *u);

#endif
