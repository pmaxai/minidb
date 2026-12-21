/* Matrix products on Intel AMX tiles in 8 bits (embed method bert_amx8):
 * twice the products per instruction of bf16 (amx.h) and half the bytes of
 * weights to read.
 *
 * Y = X·Wᵀ + b with W in −127 … 127 at a scale per output, X at a scale per
 * row. Transformer activations have a few numbers per row that are far
 * larger than all others (nearly always at the same places); a scale that
 * covers them leaves little for the rest. They are cut off at a limit, and
 * what is beyond it is multiplied in floats (Extra).
 *
 * Ownership: amx8_pack returns a malloc'd Amx8Mat freed by amx8_free;
 * amx8_act a malloc'd Act8 freed by act8_free. */
#ifndef MINIDB_AMX8_H
#define MINIDB_AMX8_H

#include <stdbool.h>
#include <stdint.h>

/* True on processors with AMX-INT8 whose tiles amx.h may use. */
bool amx8_ready(void);

typedef struct Amx8Mat Amx8Mat;
/* W is out × in (a PyTorch Linear weight). */
Amx8Mat *amx8_pack(const float *W, int out, int in);
void amx8_free(Amx8Mat *m);

/* T rows of inputs in 8 bits. */
typedef struct Act8 Act8;
/* limit: numbers beyond so many times their row's mean size are cut off. */
Act8 *amx8_act(const float *X, int T, int in, float limit);
void act8_free(Act8 *a);

/* Y[t][o] = b[o] + X[t]·W[o] for all rows of a and o0 ≤ o < o1 (o0 a
 * multiple of 16; rows of Y are out floats apart); gelu: GELU of that. */
void amx8_linear(const Amx8Mat *m, const Act8 *a, const float *b, int o0, int o1, bool gelu, float *Y);

#endif
