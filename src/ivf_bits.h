/* Short codes of an ivf index's members (method ivf_est): of each row's
 * difference e = x − c to its list's centroid the signs (1 bit per
 * dimension), and apart the sizes in 2 more bits. With v = the vector a
 * code stands for (±1, or −3.5 … 3.5) and any vector w,
 *
 *   e·w ≈ (|e|² / v·e) · (v·w)
 *
 * has no bias, and an error of about |w| · |v⊥| · |e|² / (v·e) / √(dims − 1),
 * v⊥ = the part of v across e, as if v were taken in a random direction
 * (RaBitQ; embeddings need no random rotation first, ivf_est.c measures
 * the error at the build). With w = q − c this judges a row's distance:
 * from its signs, one cache line for 384 dimensions, well enough to drop
 * two of three rows of the query's own cluster and 98 of 100 others; from
 * all 3 bits nearly all but the ones wanted.
 *
 * The first code: ⌈dims / 64⌉ words of signs, then BitNum. The second:
 * the words of the two size bits, high then low (inverted for negative
 * differences, so that sign, high, low is a number from 0 to 7, v + 3.5),
 * then BitNum. */
#ifndef MINIDB_IVF_BITS_H
#define MINIDB_IVF_BITS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "arena.h"

/* Half the squared distance is about
 *   (|q|² / 2 − q·m) + b − a · (v·q), give or take err · |q − c|. */
typedef struct BitNum {
    float a, b, err;
    float ones; /* the signs that are +; the sum of the numbers 0 to 7 */
} BitNum;

/* Bytes per row of the two codes; 0: too few dimensions for them. */
size_t bits_stride(uint32_t dims);
size_t bits_stride2(uint32_t dims);
/* The codes of x in the list with centroid c, which is at m (|m|² = mm)
 * from the point that queries are measured from: the nearer that is to the
 * rows, the less is lost when q is rounded; returns |x − c|. */
float bits_code(const float *x, const float *c, const float *m, float mm, uint32_t dims, void *out, void *out2);

/* A query: q (from that point) in 4 and in 6 bits per dimension, one plane per bit. */
typedef struct BitQuery {
    uint32_t dims, words;
    size_t pad;       /* words per plane, a multiple of 8 */
    size_t stride, stride2;
    uint64_t *plane, *plane2; /* aligned to 64 */
    float step, zero;   /* s·q = step · (2·u − 15·ones) + zero */
    float step2, zero2; /* v·q = step2 · (u − 31.5·ones) + zero2 */
    float round, round2; /* what rounding q adds to |q − c|² in the errors */
    /* for the scan by tables (bits_scan_cols; made by bits_tables when first
     * wanted): per 4 dimensions the 16 sums of q over the dimensions whose
     * bit is set, in 0 … 127: s·q = tstep · (the sum of a row's entries) + tzero */
    const float *q;
    uint8_t *tab;     /* 16 bytes per group of 4 dimensions, aligned to 64; NULL: not made */
    float tstep, tzero, tround; /* (tround: as round) */
} BitQuery;
void bits_query(BitQuery *b, const float *q, uint32_t dims, Arena *a);

/* The first codes of a list's rows by columns, for a scan by tables: in
 * blocks of BITS_BLOCK rows, per block one line of 64 bytes for every 8
 * dimensions (byte r: row r's two groups of 4 signs), then the rows' a, b
 * and err. A group of signs picks one of 16 partial sums of the query
 * from a table in a register, 64 rows per instruction and exact in the
 * query up to a part in 127 of a group's range, where the planes' scan
 * takes a population count per word and plane of each row (measured on a
 * processor without AVX-512 VPOPCNTDQ, 384 dimensions: 75 cycles a row by
 * planes, 6 by tables; with VPOPCNTDQ 8 by planes, 4 by tables, and with
 * lists that come from memory 17 and 13). */
enum { BITS_BLOCK = 64 };
/* Whether this processor has the kernel and the codes are of a size for it. */
bool bits_cols_have(uint32_t dims);
/* Whether searches gain by it: 1.35-1.55x without VPOPCNTDQ, 0.95-1.01x with it. */
bool bits_cols_faster(void);
/* Bytes for n rows; from one block to the next. */
size_t bits_cols_room(uint32_t dims, uint32_t n);
size_t bits_cols_block(uint32_t dims);
/* cols from the n rows' first codes (bits_stride apart). */
void bits_cols_make(const uint8_t *codes, uint32_t n, uint32_t dims, uint8_t *cols);
void bits_tables(BitQuery *b, Arena *a);
/* bits_scan on the columns of n rows (from a block's start): the same
 * rows up to what the two ways round the query by. */
uint32_t bits_scan_cols(const BitQuery *b, const uint8_t *cols, uint32_t n, float base, float slack, float lim, uint32_t *out,
                        float *est, float *low);
/* For tests: the kernel of this processor (2: AVX-512, 1: AVX2, 0: none), and the scan with kernel isa. */
int bits_cols_kernel(void);
uint32_t bits_scan_cols_isa(int isa, const BitQuery *b, const uint8_t *cols, uint32_t n, float base, float slack, float lim,
                            uint32_t *out, float *est, float *low);

/* Which of the n rows at codes may be within lim (half a squared
 * distance), judged by the first code: base = |q|² / 2 − q·m, slack = how
 * many errors to allow · √(|q − c|² + round). Their numbers go to out,
 * their estimates to est, the least they may be to low (room for n each);
 * returns how many. */
uint32_t bits_scan(const BitQuery *b, const uint8_t *codes, uint32_t n, float base, float slack, float lim, uint32_t *out,
                   float *est, float *low);
/* The estimate for one row from both codes; *err: its error for
 * √(|q − c|² + round2) = 1. */
float bits_refine(const BitQuery *b, const uint8_t *code, const uint8_t *code2, float base, float *err);
/* For tests: a query's nb planes (pad words apart, zeroed by the caller), its
 * step and the sum of its rounded numbers; returns what the rounding lost.
 * way 0: one dimension at a time; 1: with AVX2 if the processor has it (as
 * bits_query makes them unless MINIDB_IVF_QPLANES=plain). */
double bits_planes(int way, const float *q, uint32_t dims, int nb, double cut, size_t pad, uint64_t *plane, double *step,
                   double *sum);

#endif
