/* Area `distance` (SPEC "Alternatives"): the loops behind vec_distance_*.
 * Every method accumulates in 64-bit floats (products of two floats are
 * exact in a double), so methods differ only in summation order (~1e-16
 * relative), far inside the 1e-5 the tests allow.
 *
 * Methods: scalar_f64 (reference loop), avx2_f64 (AVX2 + FMA, 4 doubles
 * per register, chosen when the processor has them). MINIDB_DISTANCE picks
 * one for the run; an unknown or unsupported name falls back to the
 * default.
 *
 * Ownership: methods are static; nothing to free. */
#ifndef MINIDB_DISTANCE_H
#define MINIDB_DISTANCE_H

#include <stdbool.h>
#include <stdint.h>

typedef struct DistanceMethod {
    const char *name;
    double (*l2sq)(const float *a, const float *b, uint32_t n);
    /* out[0] = a·b, out[1] = a·a, out[2] = b·b */
    void (*cos3)(const float *a, const float *b, uint32_t n, double out[3]);
} DistanceMethod;

/* The method for this run (resolved once). */
const DistanceMethod *distance_method(void);
/* The default method's name on this processor. */
const char *distance_default_name(void);

double distance_l2(const float *a, const float *b, uint32_t n);
/* 1 - cosine similarity; false if either vector is all zeros. */
bool distance_cosine(const float *a, const float *b, uint32_t n, double *out);

#endif
