/* NEON kernels for ARM64 (every ARMv8 processor has them), next to the
 * AVX2 and AVX-512 ones of the modules that use them:
 *  - distance.c: method neon_f32b (blocks of 32 floats summed in f32,
 *    the blocks' sums in f64, as avx2_f32b),
 *  - ivf.c, vcache.c, vcache_kern.c: products and coding of the vector
 *    index and the int8 copies,
 *  - bert_ops.c, embed.c: the text models (their 8-bit products are in
 *    mat8_neon.c),
 *  - reader.c: the next special byte of the input,
 *  - fts_topk.c: rows that can be among the first k by rank.
 * Pure functions on caller memory. On other processors this module is
 * empty; unittests/test_neon.c compiles it there against a small C model
 * of the intrinsics (neon_model.h) and compares each kernel with plain
 * loops. */
#ifndef MINIDB_NEON_H
#define MINIDB_NEON_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#if defined(__aarch64__) || defined(NEON_MODEL)
#define HAVE_NEON 1

double neon_l2sq(const float *a, const float *b, uint32_t n);
/* out: a·b, a·a, b·b */
void neon_cos3(const float *a, const float *b, uint32_t n, double out[3]);

float neon_dot(const float *a, const float *b, uint32_t n);
void neon_dot4(const float *x, const float *const c[4], uint32_t n, float out[4]);
/* a[i] += x[i] */
void neon_add_f64(double *a, const float *x, uint32_t n);
void neon_add_f32(float *a, const float *x, uint32_t n);

/* q·c for n ≤ 4096, |q| ≤ 32767 */
int64_t neon_dot_i16_i8(const int16_t *q, const int8_t *c, uint32_t n);
/* NEON_TARGETS: this compiler can make a function for more instructions than
 * the whole program is built for ("+…": what that has and these; older ones
 * do not know the attribute). */
#if defined(__apple_build_version__) ? __clang_major__ >= 15 : defined(__clang__) ? __clang_major__ >= 16 : 1
#define NEON_TARGETS 1
#endif
/* NEON_SDOT: … the ARMv8.2 dot product instructions, in functions marked
 * NEON_SDOT_FN. */
#if defined(NEON_MODEL) || defined(__ARM_FEATURE_DOTPROD)
#define NEON_SDOT 1 /* the whole program is built for it */
#define NEON_SDOT_FN
#elif defined(NEON_TARGETS)
#define NEON_SDOT 2
#define NEON_SDOT_FN __attribute__((target("+dotprod")))
#endif

/* NEON_I8MM: the same for the matrix products of ARMv8.6 (bytes: I8MM). */
#if defined(NEON_MODEL) || defined(__ARM_FEATURE_MATMUL_INT8)
#define NEON_I8MM 1
#define NEON_I8MM_FN
#elif defined(NEON_TARGETS)
#define NEON_I8MM 2
#define NEON_I8MM_FN __attribute__((target("+dotprod+i8mm")))
#endif
bool neon_has_i8mm(void);
/* NEON_BF16: … for the matrix products of bf16 numbers. */
#if defined(NEON_MODEL) || defined(__ARM_FEATURE_BF16_VECTOR_ARITHMETIC)
#define NEON_BF16 1
#define NEON_BF16_FN
#elif defined(NEON_TARGETS)
#define NEON_BF16 2
#define NEON_BF16_FN __attribute__((target("+bf16")))
#endif
bool neon_has_bf16(void);

/* The same for q = 256·h + l, both arrays padded with zeros to 16, with
 * the ARMv8.2 dot product instructions, where the processor has them. */
bool neon_has_sdot(void);
int64_t neon_dot_split(const int8_t *h, const int8_t *l, const int8_t *c, uint32_t n);
/* vcache_kern.h: stat and code */
void neon_stat(const float *x, uint32_t d, double *ss, float *mx);
double neon_code(const float *x, uint32_t d, float f, double rn, double inv, int8_t *c, int lim);

/* bert_ops.h */
void neon_linear(const float *X, int T, int in, const float *W, const float *b, int out, int o0, int o1, float *Y);
void neon_axpy(float *restrict c, const float *restrict v, float p, int n);
void neon_gelu(float *v, size_t n);
void neon_layernorm(float *x, int n, const float *w, const float *b, float eps);

/* For 16 rows, a bit each: count[i] > 0 and len[i] ≤ the number whose
 * bytes are lo[c], hi[c], c = count[i], at most 15 (fts_topk.c). */
uint32_t neon_short_rows(const uint8_t *count, const uint16_t *len, const uint8_t lo[16], const uint8_t hi[16]);

/* The first of these bytes in s[i .. n): ; ' " ` [ - / — or a place at
 * most 15 before n. */
size_t neon_next_special(const char *s, size_t i, size_t n);
#endif

#endif
