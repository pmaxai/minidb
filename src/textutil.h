/* UTF-8 helpers and pattern matching (LIKE, GLOB).
 *
 * Ownership: pure functions over caller-owned byte ranges. */
#ifndef MINIDB_TEXTUTIL_H
#define MINIDB_TEXTUTIL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Decodes the code point at s[*i] and advances *i. Invalid bytes decode
 * as themselves (one byte each), so any input is safe. */
uint32_t utf8_next(const char *s, size_t n, size_t *i);
/* Number of code points. */
size_t utf8_length(const char *s, size_t n);
/* Byte offset of code point number `cp` (clamped to n). */
size_t utf8_offset(const char *s, size_t n, size_t cp);

/* SQL LIKE: % and _, ASCII letters case-insensitive; esc = 0 for none. */
bool like_match(const char *pat, size_t pn, const char *s, size_t sn, uint32_t esc);
/* SQL GLOB: *, ?, [...], case-sensitive. */
bool glob_match(const char *pat, size_t pn, const char *s, size_t sn);

#endif
