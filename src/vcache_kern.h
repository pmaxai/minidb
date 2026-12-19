/* Coding kernels of the vector cache (vcache.c), on caller memory.
 * stat: |x|² (in doubles) and max |x_j| of a d-long vector. code: codes
 * c_j = round(x_j·f) clamped to ±lim, and Σ (x_j·rn − c_j·inv)² in
 * doubles (the error the bounds use). The AVX2 versions exist on x86
 * only; the caller checks the processor. */
#ifndef MINIDB_VCACHE_KERN_H
#define MINIDB_VCACHE_KERN_H

#include <stdint.h>

void vc_stat_scalar(const float *x, uint32_t d, double *ss, float *mx);
double vc_code_scalar(const float *x, uint32_t d, float f, double rn, double inv, int8_t *c, int lim);
#if defined(__x86_64__) || defined(__i386__)
void vc_stat_avx2(const float *x, uint32_t d, double *ss, float *mx);
double vc_code_avx2(const float *x, uint32_t d, float f, double rn, double inv, int8_t *c, int lim);
#endif

#endif
