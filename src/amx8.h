/* Matrix products on Intel AMX tiles in int8 (embed method bert_amx_int8):
 * Y = X·Wᵀ + b with W quantized once per output row (scale = max|w|/127)
 * and X per row of each product (scale = max|x|/127), TDPBSSD sums in
 * int32, Y = sum · sx · sw + b in f32. Twice the multiply-adds of a bf16
 * tile per instruction, a quarter of f32's bytes; less precise than bf16.
 * Only with AMX-INT8 (amx8_ready).
 *
 * Ownership: amx8_pack returns a malloc'd Amx8Mat freed by amx8_free;
 * amx8_act returns a malloc'd Amx8Act freed by amx8_act_free. */
#ifndef MINIDB_AMX8_H
#define MINIDB_AMX8_H

#include <stdbool.h>
#include <stdint.h>

typedef struct Amx8Mat Amx8Mat;
typedef struct Amx8Act Amx8Act;

bool amx8_ready(void);

/* W is out × in (a PyTorch Linear weight). NULL when !amx8_ready(). */
Amx8Mat *amx8_pack(const float *W, int out, int in);
void amx8_free(Amx8Mat *m);

/* X (T × in) quantized for products with m: rows padded to 16, inputs to
 * the matrix's 64-wide blocks. */
Amx8Act *amx8_act(const Amx8Mat *m, const float *X, int T);
void amx8_act_free(Amx8Act *a);

/* Y[t][o] = b[o] + X[t]·W[o] for t < T, o0 ≤ o < o1 (o0 a multiple of 16;
 * Y rows `out` floats apart). */
void amx8_linear(const Amx8Mat *m, const Amx8Act *a, const float *b, int o0, int o1, float *Y);

#endif
