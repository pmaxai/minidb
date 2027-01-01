/* Area vector_parse, method blocks: the numbers of a vector's text,
 * "[0.0123,-0.5,…]", read four at a time with AVX-512 (VBMI, VBMI2,
 * VPOPCNTDQ: Intel from Ice Lake, AMD from Zen 4): the
 * commas of 64 bytes are found at once, and four numbers' digits are moved
 * into 16 bytes each by one instruction, so that no number waits for the
 * one before it. The floats are those that vector_from_json makes one by
 * one (method numbers): a whole number of digits divided by a power of ten,
 * rounded once. Numbers of another kind (an exponent, more than 16
 * characters, other spaces than blanks in front) are read one by one as
 * before, and so is a text that is no list of numbers at all.
 *
 * Nothing is allocated. */
#ifndef MINIDB_VECBLOCKS_H
#define MINIDB_VECBLOCKS_H

#include <stdbool.h>
#include <stddef.h>

/* This processor has the instructions and MINIDB_VECTOR_PARSE does not say
 * `numbers`. */
bool vecblocks_ready(void);
/* … whatever the method says (unit tests). */
bool vecblocks_there(void);
/* How many numbers s[0 .. n) = "[…]" has if it is a list of them: its
 * commas and one. */
size_t vecblocks_count(const char *s, size_t n);
/* The numbers of s[0 .. n), which begins with '[', ends with ']' and has
 * count − 1 commas, into out[0 .. count). False: it is not a list of
 * numbers (or not one this can tell: the caller reads it one by one). */
bool vecblocks_numbers(const char *s, size_t n, float *out, size_t count);

#endif
