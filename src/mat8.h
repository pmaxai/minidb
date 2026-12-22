/* Matrix products and attention of the text models in 8 bits (embed
 * methods bert_amx8, on Intel's AMX tiles, and bert_int8, with the vector
 * instructions of other processors: AVX-512 VNNI, AVX2, NEON): a quarter
 * of the bytes of f32 to read, and two to eight times the products per
 * instruction.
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
 * Ownership: mat8_pack returns a malloc'd Mat8 freed by mat8_free;
 * act8_make a malloc'd Act8 freed by act8_free. */
#ifndef MINIDB_MAT8_H
#define MINIDB_MAT8_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "amx.h"

/* Picks the kernels, once for the program, before anything else here:
 * tiles if they are wanted and there, else the best vector instructions.
 * False if this processor has none. */
bool mat8_ready(bool tiles);

typedef struct Mat8 Mat8;
/* W is out × in (a PyTorch Linear weight). Its bytes go to room, which
 * has mat8_room(out, in) of them, 64-byte aligned, and stays the
 * caller's: the matrices of a model, one behind the other as they are
 * used, in large pages. */
size_t mat8_room(int out, int in);
Mat8 *mat8_pack(const float *W, int out, int in, void *room);
void mat8_free(Mat8 *m);
/* The rounding of W, as noise: its share of the squares, an average over
 * the outputs. */
float mat8_noise(const Mat8 *m);

/* Rows of inputs in 8 bits, with room for T of them. */
typedef struct Act8 Act8;
Act8 *act8_make(int T, int in, bool gelu);
void act8_free(Act8 *a);
/* The rows are those of X. */
void act8_fill(Act8 *a, const float *X, int rows);
/* GELU'd rows come from a product instead: act8_begin, then
 * mat8_linear_gelu for all outputs (parts may run at the same time), then
 * act8_end. */
void act8_begin(Act8 *a, int rows);
void act8_end(Act8 *a);

/* Y[t][o] = b[o] + X[t]·W[o] for all rows of a and o0 ≤ o < o1 (o0 a
 * multiple of 16; rows of Y are out floats apart). */
void mat8_linear(const Mat8 *m, const Act8 *a, const float *b, int o0, int o1, float *Y);
/* The same, GELU'd, as the inputs next (as many as m has outputs). */
void mat8_linear_gelu(const Mat8 *m, const Act8 *a, const float *b, int o0, int o1, Act8 *next);

/* Attention with the kernels picked: amx.h's amx_attention, amx_keys_room
 * and amx_keys on tiles, else the same in f32. */
void mat8_attention(const Attention *a, int h0, int h1, int q0, int q1);
size_t mat8_keys_room(int T, int H, int heads);
void mat8_keys(void *room, const float *K, const float *V, int T, int H, int heads, int t0, int t1);

#endif
