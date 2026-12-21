/* Area `distance` (SPEC "Alternatives"): the loops behind vec_distance_*.
 * scalar_f64 and avx2_f64 accumulate in 64-bit floats (products of two
 * floats are exact in a double), so they differ only in summation order
 * (~1e-16 relative). avx2_f32b (default with AVX2) sums cosine products in
 * 32-bit floats over blocks of 32 elements and the blocks in doubles, and
 * L2 squared differences the same way: ~1e-8 relative on distances, far
 * inside the 1e-5 the tests allow.
 *
 * Methods: scalar_f64 (reference loop), avx2_f64 (AVX2 + FMA, 4 doubles
 * per register), avx2_f32b (see above), avx512_f32b (the same with 16
 * lanes; no gain measured, so not the default). MINIDB_DISTANCE picks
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
/* Is it built in, and can this processor run it? */
bool distance_available(const char *name);

double distance_l2(const float *a, const float *b, uint32_t n);
/* 1 - cosine similarity; false if either vector is all zeros. */
bool distance_cosine(const float *a, const float *b, uint32_t n, double *out);

#endif
