/* f32 kernels of the BERT forward pass (bert_ops.c). They work on caller
 * memory and own nothing; bert_ops_init picks the AVX2+FMA versions when
 * the processor has them (call it once before the others). */
#ifndef MINIDB_BERT_OPS_H
#define MINIDB_BERT_OPS_H

#include <stdbool.h>
#include <stddef.h>

void bert_ops_init(void);
/* MINIDB_EMBED=bert_f32_erff: GELU with libm's erff (no fused tile GELU). */
bool bert_ops_libm_gelu(void);
float bert_dot(const float *a, const float *b, int n);
/* c += p · v over n floats. */
void bert_axpy(float *restrict c, const float *restrict v, float p, int n);
/* Y[t][o] = b[o] + X[t]·W[o] for t < T, o0 ≤ o < o1 (W is out × in, as in
 * a PyTorch Linear; Y rows are out floats apart). */
void bert_linear_range(const float *X, int T, int in, const float *W, const float *b, int out, int o0, int o1,
                       float *Y);
/* GELU (erf form) in place. */
void bert_gelu(float *v, size_t n);
/* LayerNorm of one row of n values in place (weights w, biases b). */
void bert_layernorm(float *x, int n, const float *w, const float *b, float eps);
/* x += a, then bert_layernorm. */
void bert_add_layernorm(float *x, const float *a, int n, const float *w, const float *b, float eps);

#endif
