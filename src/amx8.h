/* Matrix products on Intel AMX tiles in 8 bits (embed method bert_amx8):
 * twice the products per instruction of bf16 (amx.h) and half the bytes of
 * weights to read.
 *
 * Y = X·Wᵀ + b with W in −127 … 127 at a scale per output, X in −128 …
 * 127 at a scale per row. Transformer activations have a few numbers per
 * row that are far larger than all others (nearly always at the same
 * places); a scale that covers them leaves little for the rest. They are
 * cut off, and what is beyond goes into the same integer sums with 16-bit
 * products. The sums are exact, so a row's result does not depend on the
 * rows next to it or on how the work is split.
 *
 * GELU'd numbers (Act8 made by act8_gelu) are at least −0.17 and mostly
 * near 0: they are 0 … 255 at one fixed scale, so a product writes them
 * straight as the next one's input.
 *
 * Ownership: amx8_pack returns a malloc'd Amx8Mat freed by amx8_free;
 * act8_make a malloc'd Act8 freed by act8_free. */
#ifndef MINIDB_AMX8_H
#define MINIDB_AMX8_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* True on processors with AMX-INT8 whose tiles amx.h may use. */
bool amx8_ready(void);

typedef struct Amx8Mat Amx8Mat;
/* W is out × in (a PyTorch Linear weight). Its bytes go to room, which
 * has amx8_room(out, in) of them, 64-byte aligned, and stays the
 * caller's: the matrices of a model, one behind the other as they are
 * used, in large pages. */
size_t amx8_room(int out, int in);
Amx8Mat *amx8_pack(const float *W, int out, int in, void *room);
void amx8_free(Amx8Mat *m);
/* The rounding of W, as noise: its share of the squares, an average over
 * the outputs. */
float amx8_noise(const Amx8Mat *m);

/* Rows of inputs in 8 bits, with room for T of them. */
typedef struct Act8 Act8;
Act8 *act8_make(int T, int in, bool gelu);
void act8_free(Act8 *a);
/* The rows are those of X. */
void act8_fill(Act8 *a, const float *X, int rows);
/* GELU'd rows come from a product instead: act8_begin, then
 * amx8_linear_gelu for all outputs (parts may run at the same time), then
 * act8_end. */
void act8_begin(Act8 *a, int rows);
void act8_end(Act8 *a);
/* Products read only inputs i0 ≤ i < i1 of a's rows (multiples of 64;
 * GELU'd rows: the first or the second half, as split at kb / 2): sums
 * over part of the inputs, to be added up with the others' (no bias). */
void act8_inputs(Act8 *a, int i0, int i1);

/* Y[t][o] = b[o] + X[t]·W[o] for all rows of a and o0 ≤ o < o1 (o0 a
 * multiple of 16; rows of Y are out floats apart). */
void amx8_linear(const Amx8Mat *m, const Act8 *a, const float *b, int o0, int o1, float *Y);
/* The same, GELU'd, as the inputs next (as many as m has outputs). */
void amx8_linear_gelu(const Amx8Mat *m, const Act8 *a, const float *b, int o0, int o1, Act8 *next);

#endif
