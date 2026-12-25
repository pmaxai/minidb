/* Byte encoding for the file (docs/STORAGE.md): little-endian integers,
 * length-prefixed strings, and rows as tagged values.
 *
 * Row format: per value one tag byte, then NULL: nothing; INT: i64;
 * REAL: f64 bits; TEXT/BLOB: u32 length + bytes; VECTOR: u32 dims +
 * dims × f32.
 *
 * Ownership: encoders append to the caller's StrBuf. Decoded TEXT/BLOB
 * values point into the input; decoded vectors are copied into the arena
 * (aligned). */
#ifndef MINIDB_CODEC_H
#define MINIDB_CODEC_H

#include "arena.h"
#include "strbuf.h"
#include "value.h"

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

void enc_u8(StrBuf *sb, uint8_t v);
void enc_u32(StrBuf *sb, uint32_t v);
void enc_i64(StrBuf *sb, int64_t v);
/* u32 length + bytes; NULL is encoded as length 0xFFFFFFFF. */
void enc_str(StrBuf *sb, const char *s);
void enc_value(StrBuf *sb, Value v);
/* The same in two steps, for many values written into one reserved place:
 * the bytes enc_value writes for v, and v written at p (the end returned). */
size_t enc_value_size(Value v);
uint8_t *enc_value_at(uint8_t *p, Value v);

/* Reader over a byte range; any read past the end clears ok. */
typedef struct Dec {
    const uint8_t *p, *end;
    bool ok;
} Dec;

uint8_t dec_u8(Dec *d);
uint32_t dec_u32(Dec *d);
int64_t dec_i64(Dec *d);
/* A NUL-terminated copy in the arena, or NULL (encoded NULL or error). */
char *dec_str(Dec *d, Arena *a);
Value dec_value(Dec *d, Arena *a);
/* Passes over a value. */
void dec_skip(Dec *d);
/* If a vector is next: its bytes (little-endian floats, as they lie in the
 * input) and dimensions, and passes over it; else NULL. */
const uint8_t *dec_vector_at(Dec *d, uint32_t *dims);

enum { TAG_NULL = 0, TAG_INT, TAG_REAL, TAG_TEXT, TAG_BLOB, TAG_VECTOR };
/* The next value if it is a number, into v (else nothing is read): for
 * loops over many rows. */
static inline bool dec_number(Dec *d, Value *v) {
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
    (void)d, (void)v;
    return false;
#else
    if (d->end - d->p < 9) return false;
    if (*d->p == TAG_INT) {
        int64_t i;
        memcpy(&i, d->p + 1, 8);
        *v = v_int(i);
    } else if (*d->p == TAG_REAL) {
        double r;
        memcpy(&r, d->p + 1, 8);
        *v = v_real(r);
    } else {
        return false;
    }
    d->p += 9;
    return true;
#endif
}
/* dec_skip, quick for a number. */
static inline void dec_pass(Dec *d) {
    if (d->end - d->p >= 9 && (*d->p == TAG_INT || *d->p == TAG_REAL)) d->p += 9;
    else dec_skip(d);
}

#endif
