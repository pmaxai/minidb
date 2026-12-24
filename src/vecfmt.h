/* Area `vector_text`: the numbers of a vector as decimal digits.
 *
 * Two forms leave the program: a vector in a `--json` row, each number as
 * printf's "%.9g" (nine digits tell every 32-bit float apart), and a vector
 * as text (vec_to_json, a vector turned into text), each number with the
 * fewest digits p for which printf's "%.{p}g" reads back as the same float.
 *
 * Method `digits` (the default): a float is m · 2^e with m < 2^24, so its
 * first nine decimal digits and what is left of it are integers of at
 * most 128 bits; both forms are made from them, the same bytes as printf
 * gives, without it. Numbers this does not cover (below 1.1e-22, not
 * finite, or a candidate too near the edge of what reads back to decide
 * as strtod would) take method `printf`'s way, as all do with
 * MINIDB_VECTOR_TEXT=printf.
 *
 * Ownership: everything is written into the caller's buffers. */
#ifndef MINIDB_VECFMT_H
#define MINIDB_VECFMT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "strbuf.h"

/* Bytes one number takes at most, with printf's terminator. */
enum { VECFMT_MAX = 32 };

/* f as "%.9g" writes it, into buf (VECFMT_MAX bytes, terminated); its length. */
size_t vecfmt_nine(char *buf, float f);
/* f with the fewest digits that read back, on the same terms. */
size_t vecfmt_short(char *buf, float f);
/* The same two by integer arithmetic alone: 0 when the number is not
 * covered (the caller then asks printf). Not terminated. */
size_t vecfmt_nine_digits(char *buf, float f);
size_t vecfmt_short_digits(char *buf, float f);

/* The n numbers of v as a row shows them: "a, b, c", null for what is not
 * finite. */
void vecfmt_row(StrBuf *sb, const float *v, uint32_t n);
/* … and as text: "a,b,c". */
void vecfmt_text(StrBuf *sb, const float *v, uint32_t n);

#endif
