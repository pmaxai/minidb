/* What the kernels of mat8.h share: mat8.c (memory, what is cut off, the
 * choice of kernels), mat8_avx512.c (AMX tiles, or AVX-512 VNNI),
 * mat8_avx2.c, mat8_neon.c and mat8_i8mm.c.
 *
 * All but mat8_i8mm.c read the weights in the same places, 4 inputs of an
 * output next to each other as the instructions for 8-bit products want them. The inputs
 * of tiles lie as tiles, those of the others row by row. */
#ifndef MINIDB_MAT8_INT_H
#define MINIDB_MAT8_INT_H

#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "mat8.h"
#include "util.h"

/* Bytes of 16 outputs × 64 inputs, or of 16 rows × 64 inputs: a tile. */
enum { TILE = 1024 };

struct Mat8 {
    int out, in;
    int ob, kb;     /* blocks of 16 outputs and of 64 inputs */
    int8_t *tiles;  /* (not owned) tile (o, k) at (o·kb + k)·1024: row r, byte 4n + i holds W[16o + n][64k + 4r + i] */
    float *scale;   /* per output (padded to 16): W = number · scale */
    int32_t *sum;   /* per output: its numbers' sum */
    float noise;    /* mat8_noise */
};

/* Up to so many rows are multiplied in tiles of just as many rows; with
 * more, the last tile is filled up with zeros. */
enum { FEW = 32 };

/* What number j of row t was cut off by, in units of the row's scale. */
typedef struct Extra {
    int t, j, by;
} Extra;

/* Inputs cut off in many rows (`HOT` of them at most) are multiplied for
 * every row, as pairs; the others from a list per row. */
enum { HOT = 4 };

struct Act8 {
    int T, in;
    bool gelu;    /* 0 … 255 for −GELU_LOW … GELU_CUT, else −128 … 127 (stored 128 higher unless Mat8Ops.tiles) */
    int kb;       /* blocks of 64 inputs */
    size_t row, col; /* bytes from one row (of 16) to the next, from one block of inputs to the next */
    uint8_t *x;   /* act8_line says where */
    float *scale; /* per row (gelu: all the same) */
    VEC(Extra) found;     /* in any order */
    pthread_mutex_t mu;   /* found, while products write */
    Extra *extra;         /* row t's are extra[first[t]] … (without the hot ones) */
    size_t cap;
    int *first;           /* T + 1 */
    int nhot, hot[HOT];
    int16_t *hotby;       /* HOT per row */
    int *count;           /* per input, zeros between uses */
};

/* Inputs 64k … 64k + 63 of row t. */
static inline uint8_t *act8_line(const Act8 *a, int t, int k) {
    return a->x + (size_t)(t / 16) * (size_t)a->kb * TILE + (size_t)(t % 16) * a->row + (size_t)k * a->col;
}

/* The larger inputs are cut off at so many times the mean size of their
 * row, GELU'd ones at a fixed size (its scale is built into GELU: it is
 * the inputs around 0 that it bends). Measured on 58 texts with the
 * bundled models: about one number per row is cut off, and the vectors'
 * cosines to those in f32 are the same as with exact inputs of the second
 * feed-forward product (EXPERIMENTS.md). */
#define CUT 8.0f
#define GELU_CUT 3.0f
#define GELU_LOW 0.17f
#define GELU_UNIT (255 / (GELU_CUT + GELU_LOW)) /* numbers per 1.0 */

/* Where a product's results go: floats, or GELU'd bytes of next (and
 * what was cut off). */
typedef struct Out {
    float *Y;
    Act8 *next;
    VEC(Extra) found;
} Out;

/* A number of a row that a byte does not hold is `by` larger than what is
 * stored. */
void act8_found(Act8 *a, int t, int j, int by);

typedef struct Mat8Ops {
    bool tiles;
    void (*pack)(Mat8 *m, const float *W);       /* m's numbers from W */
    void (*rows)(Act8 *a, const float *X);       /* a->T rows of a from X, act8_found for what is cut off */
    void (*product)(const Mat8 *m, const Act8 *a, const float *b, int o0, int o1, Out *o);
    void (*attention)(const Attention *a, int h0, int h1, int q0, int q1);
    size_t (*keys_room)(int T, int H, int heads);
    void (*keys)(void *room, const float *K, const float *V, int T, int H, int heads, int t0, int t1);
    void (*laid)(Act8 *a);                       /* or NULL: a's rows are complete; into the order that `product` reads */
} Mat8Ops;

/* Kernels for this processor, or NULL. */
const Mat8Ops *mat8_tiles(void);
const Mat8Ops *mat8_avx512(void);
const Mat8Ops *mat8_avx2(void);
const Mat8Ops *mat8_neon(void);
const Mat8Ops *mat8_i8mm(bool halves); /* attention in bf16 (where the processor can), not f32 */
/* These from now on, instead of mat8_ready's (unittests/test_mat8.c). */
void mat8_use(const Mat8Ops *o);

#endif
