/* NEON kernels of the vector index, next to the AVX2 and AVX-512 ones in
 * ivf_bits.c, ivf_bytes.c and ivf_sure.c, which say what they work out:
 * the same integers, and floats by the same operations. Pure functions on
 * caller memory; empty on other processors (tested there on the C model of
 * the intrinsics, unittests/test_ivf_neon.c). */
#ifndef MINIDB_IVF_NEON_H
#define MINIDB_IVF_NEON_H

#include "ivf_bits.h"
#include "neon.h"

#ifdef HAVE_NEON
/* ivf_bits.c: tables_plain (groups: a multiple of 2). */
void neon_bit_tables(const float *q, uint32_t groups, uint8_t *tab, float *range, double *least, double *all, float *lost);
/* bits_scan_cols, and bits_scan for rows one after the other. */
uint32_t neon_scan_cols(const BitQuery *b, const uint8_t *cols, uint32_t n, float base, float slack, float lim, uint32_t *out,
                        float *est, float *low);
uint32_t neon_scan_rows(const BitQuery *b, const uint8_t *codes, uint32_t n, float base, float slack, float lim, uint32_t *out,
                        float *est, float *low);
/* 4 · (the query's 6 planes weighted over the signs) + 2 · (… over the
 * high size bits) + (… over the low ones): refine_words. */
uint32_t neon_refine(const BitQuery *b, const uint8_t *code, const uint8_t *code2);
/* planes_plain's second half: dims numbers as levels 0 … 2^nb − 1 and their
 * planes; returns what is lost, *sum: of the rounded numbers. */
double neon_planes(const float *q, uint32_t dims, int nb, double half, double step, size_t pad, uint64_t *plane, double *sum);

/* ivf_bytes.c: out[r] = Σ q·c over the n rows of c (pad bytes each, a
 * multiple of 64), q as 0 … 255; sum: each row's Σ c. Only where
 * neon_has_sdot. rows: those rows of c instead of the first n. */
void neon_bytes_dots(const uint8_t *q, const int8_t *c, uint32_t pad, const int32_t *sum, int n, int32_t *out);
void neon_bytes_dots_at(const uint8_t *q, const int8_t *c, uint32_t pad, const int32_t *sum, const uint32_t *rows, int n, int32_t *out);
#endif

#endif
