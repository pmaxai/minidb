/* SQL values and the type rules that do not depend on tables:
 * numeric conversion of text, comparison order, real-to-text formatting.
 *
 * Ownership: a Value never owns its bytes. Text, blob and vector payloads
 * point into an arena (usually the statement arena) or into storage that
 * outlives the value. Copy with value_copy() to move a value to another
 * arena. */
#ifndef MINIDB_VALUE_H
#define MINIDB_VALUE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "arena.h"
#include "strbuf.h"

/* The longest text or blob a statement may build: ||, replace(), hex(),
 * quote() and group_concat() fail with too_complex past it instead of
 * exhausting memory. SQLite's default is 1e9 bytes; 256 MiB keeps a
 * doubling recursive CTE (every row kept, plus the statement arena)
 * under ~1 GB. */
#define MAX_TEXT_BYTES 268435456u

typedef enum {
    VT_NULL = 0,
    VT_INT,
    VT_REAL,
    VT_TEXT,
    VT_BLOB,
    VT_VECTOR,
} ValueType;

typedef struct Value {
    ValueType type;
    uint32_t n;              /* bytes of text/blob, dimensions of a vector */
    union {
        int64_t i;
        double r;
        const char *s;       /* text (not NUL-terminated) or blob bytes */
        const float *v;      /* vector elements */
    } u;
} Value;

static inline Value v_null(void) { Value v = {0}; return v; }
static inline Value v_int(int64_t i) { Value v = {.type = VT_INT}; v.u.i = i; return v; }
static inline Value v_real(double r) { Value v = {.type = VT_REAL}; v.u.r = r; return v; }
/* A number that was worked out: NaN is NULL (sqlite3_result_double). */
static inline Value v_result(double r) { return r != r ? (Value){.type = VT_NULL} : v_real(r); }
static inline Value v_text(const char *s, uint32_t n) {
    Value v = {.type = VT_TEXT, .n = n}; v.u.s = s; return v;
}
static inline Value v_blob(const char *s, uint32_t n) {
    Value v = {.type = VT_BLOB, .n = n}; v.u.s = s; return v;
}

const char *value_type_name(ValueType t);

/* Copies the payload of v into arena a. */
Value value_copy(Arena *a, Value v);

/* Text → number following SQLite: the longest numeric prefix
 * (leading/trailing spaces allowed). Returns VT_INT or VT_REAL.
 * *whole is set to true if the entire text was a well-formed number. */
Value text_to_number(const char *s, size_t n, bool *whole);
/* The text up to its first NUL: where SQLite's functions on C strings stop. */
static inline Value value_to_nul(Value t) {
    const char *z = t.n ? memchr(t.u.s, 0, t.n) : NULL;
    if (z) t.n = (uint32_t)(z - t.u.s);
    return t;
}
/* Decimal number at the start of s[0..n) ([+-]digits[.digits][e[+-]digits],
 * also ".5" and "5.") to the nearest double, rounded exactly as strtod
 * rounds it (exact 128-bit fast path, strtod for the rest). Returns the
 * characters used; 0 (and *out untouched) if there is no number. */
size_t parse_double(const char *s, size_t n, double *out);
/* Numeric value for arithmetic: ints and reals as is, text by prefix,
 * NULL stays NULL, blobs as text. */
Value value_to_numeric(Value v);
/* Truth value: -1 for NULL, 0 false, 1 true. */
int value_truth(Value v);
double value_as_real(Value v);
int64_t value_as_int(Value v);
/* Leading integer of text (SQLite's sqlite3Atoi64): "3.5e1" -> 3, clamped. */
int64_t value_text_int(const char *s, size_t n);
/* An integer argument as sqlite3_value_int64 reads it: text and blobs by
 * their leading integer, reals truncated (substr, round, bit operators). */
int64_t value_as_int_arg(Value v);

/* Collating sequences of text comparisons (BINARY: byte by byte; NOCASE:
 * ASCII letters folded; RTRIM: trailing spaces ignored). */
typedef enum { COLL_BINARY = 0, COLL_NOCASE, COLL_RTRIM } Collation;
/* The collation named (case-insensitive), or -1. */
int collation_find(const char *name, size_t n);
const char *collation_name(int coll);
/* value_compare with texts compared under coll. */
int value_compare_coll(Value a, Value b, int coll);
/* A text value as the collation sees it for equality and hashing (NOCASE:
 * lowercased, RTRIM: trailing spaces cut); others unchanged. */
Value value_coll_key(Arena *a, Value v, int coll);

/* SQLite ordering: NULL < numbers < text < blob (< vector). Returns <0,0,>0.
 * Text compares byte by byte (BINARY collation). */
int value_compare(Value a, Value b);

/* The digits SQLite 3.52+ prints (realtext.c), always with ".0" or an
 * exponent ("1.0e+20"). */
void format_real(StrBuf *sb, double r);
/* The same with as few digits as read back (15 to 17 at most): rows. */
void format_real_short(StrBuf *sb, double r);
bool decimal_fast(uint64_t w, int e10, double *out); /* (value.c) */
/* Converts any value to its text form (as CAST(x AS TEXT) does). */
Value value_to_text(Arena *a, Value v);

/* Appends v in the JSON encoding of the --json output. */
void value_to_json(StrBuf *sb, Value v);

#endif
