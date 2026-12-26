/* Contiguous copies of columns for filters (area filter_scan, method
 * columns): per row a kind (NULL, integer, real, text, other) and the
 * number, or the start of the text, so `col op constant` terms test a
 * table by reading one or two small arrays instead of every row block.
 * The values of expressions are kept the same way (computed.h). Built on first use and kept in
 * the table's cache set; rows are matched by position and Row
 * pointer, and each cache holds a reference on its rows (a freed address
 * could come back as another row).
 *
 * Ownership: the table's CacheSet owns the copies (cacheset.h).
 * Results go to caller memory. */
#ifndef MINIDB_COLCACHE_H
#define MINIDB_COLCACHE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "ast.h"
#include "catalog.h"

/* A text by its first 16 bytes: two big-endian numbers, zero-padded, whose
 * order is the texts' (memcmp); a text of at most 16 bytes that does not
 * end in a NUL is known by them (whole, then h is 0; one: the first is
 * enough). Of others h is a hash of parts of the text: texts that differ in
 * it are not equal. */
typedef struct TextKey {
    uint64_t a, b;
    uint32_t h;
    bool whole, one;
} TextKey;

/* `column op constant number` (op = < <= > >= = <>), as vecscan's WHERE
 * fast path and colcache_filter test it: a NULL value fails, a stored
 * value that is not a number is undecided. For colcache_filter also
 * (colcache_terms with texts): a text constant, compared through the
 * texts' keys (undecided when those are equal and one of the texts is
 * longer), and IS (OP_EQ) / IS NOT (OP_NE) NULL (k is NULL). */
typedef struct NumTerm {
    int col;
    OpKind op;
    Value k;
    TextKey key; /* a text's */
    const struct ColTree *tree; /* not NULL: a condition of several terms instead (coltree.h) */
} NumTerm;

enum { CC_UNDECIDED = 0x80000000u }; /* flag on an output position */

/* True when the area filter_scan uses the column copies. */
bool colcache_on(void);

/* Positions lo ≤ i < hi of t's rows (ascending) that pass every term
 * (AND); a row some term cannot decide (a stored value that is not a
 * number; NULL too with nulls_undecided) is listed with CC_UNDECIDED set,
 * for the caller to test in full. out needs hi − lo entries. Returns the
 * count, or (size_t)-1 when the columns cannot be cached (then nothing
 * was written). Needs t->rows.len < 2^31. */
size_t colcache_filter(Table *t, const NumTerm *nt, int n, size_t lo, size_t hi, bool nulls_undecided,
                       uint32_t *out);

/* The same for the m rows at pos, in any order (which stays); every copy
 * is brought up to date for the whole table first. */
size_t colcache_filter_at(Table *t, const NumTerm *nt, int n, const uint32_t *pos, size_t m, bool nulls_undecided, uint32_t *out);

/* The same terms for single rows in any order: the copies are brought up to
 * date for the whole table, and the narrowest one that holds the column
 * is taken. Pointers into the copies: valid for the statement. */
struct ColCache;
typedef struct ColTest {
    const uint8_t *kind; /* with iv; NULL: every value is an integer */
    const int64_t *iv, *i2;
    const uint32_t *th;
    const int8_t *i8;    /* … that fits here (else NULL), as does the constant */
    const int16_t *i16;
    bool exact;          /* the texts with the constant's key are all equal to it */
    struct ColCache *of[6]; /* term.tree's columns (TREE_COLS) */
    NumTerm term;
} ColTest;
typedef struct ColTests {
    int n;
    bool all; /* they are the whole WHERE (set by the caller) */
    ColTest t[8];
} ColTests;
/* Whether the copies of the terms' columns are there, or worth making now:
 * reading a column costs about as much as testing an eighth of its rows
 * one by one without the copy. rows: tested like that since the last call. */
bool colcache_worth(Table *t, const NumTerm *nt, int n, size_t rows);
bool colcache_tests(Table *t, const NumTerm *nt, int n, ColTests *out);
/* Which of the m rows at pos pass every term: their indexes in pos go to
 * out (room for m), with CC_UNDECIDED set where a term cannot tell (a value
 * that is not a number). Returns how many. */
size_t colcache_pass(const ColTests *c, const uint32_t *pos, size_t m, uint32_t *out);

/* The `column op constant` terms of WHERE's AND chain, and those that a tree
 * holds (OR, IN, NOT, BETWEEN …: coltree.h), at most max; *all: every term
 * is one. Other expressions than columns count once their values have copies
 * (computed.h); rows: how many rows w is about to be tested for if they
 * have not (0: that is not known, or few). A row for which one of them is
 * false is not looked at, whatever a term before it might report. */
struct EvalCtx;
/* … of n terms, into *done which; *rows: about how many the terms on columns leave. */
int colcache_terms_of(struct EvalCtx *ctx, const Expr *const *terms, int n, const Table *t, size_t *rows, NumTerm *out, int max, uint64_t *done);
int colcache_terms(struct EvalCtx *ctx, const Expr *w, const Table *t, size_t rows, NumTerm *out, int max, bool *all);
/* The rows at pos (colcache_filter's output) that WHERE keeps: undecided
 * ones are tested in full, *m = how many are left. False on an error
 * (ctx->err is not set). */
bool colcache_settle(struct EvalCtx *ctx, Expr *w, const Table *t, uint32_t *pos, size_t *m);

/* The kinds and numbers of column col (NULL if it cannot be cached):
 * kind[i] 0 NULL, 1 integer (iv[i]), 2 real (rv[i] = the double's bits
 * in iv[i]), 3 anything else, 4 text (iv[i] = its text_prefix). */
/* A text's first 8 bytes as a big-endian number, zero-padded: two texts
 * whose prefixes differ compare as their prefixes (memcmp order); equal
 * prefixes decide nothing. */
static inline uint64_t text_prefix(const char *s, uint32_t n) {
    uint64_t x = 0;
    if (n) memcpy(&x, s, n < 8 ? n : 8);
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    return __builtin_bswap64(x);
#else
    uint64_t y = 0;
    for (int i = 0; i < 8; i++) y = (y << 8) | ((const uint8_t *)&x)[i];
    return y;
#endif
}

static inline TextKey text_key(const char *s, uint32_t n) {
    const bool ends = n == 0 || s[n - 1] != 0;
    TextKey k = {text_prefix(s, n), n > 8 ? text_prefix(s + 8, n - 8) : 0, 0, ends && n <= 16, ends && n <= 8};
    if (k.whole) return k;
    uint64_t h = n; /* (up to 64 bytes from the 17th on, and the last 32: enough for paths and URLs) */
    for (uint32_t i = 16; i < n && i < 80; i += 8) h = (h ^ text_prefix(s + i, n - i)) * 0x9e3779b97f4a7c15ull, h ^= h >> 32;
    for (uint32_t i = n > 112 ? n - 32 : n; i < n; i += 8) h = (h ^ text_prefix(s + i, n - i)) * 0x9e3779b97f4a7c15ull, h ^= h >> 32;
    k.h = (uint32_t)h | 1;
    return k;
}

typedef struct ColView {
    const uint8_t *kind;
    const int64_t *iv;
    size_t n;
} ColView;
bool colcache_view(Table *t, int col, ColView *v);
/* How many of the m rows at lo and after it (of those that ix lists from
 * there) have values of each kind. */
void colcache_kinds(const ColView *v, const uint32_t *ix, size_t lo, size_t m, size_t count[5]);
/* The second halves of the keys of the column's texts (TextKey.b), whose view
 * is up to date, if the keys tell all of them (at most 16 bytes); else NULL. */
const int64_t *colcache_told_texts(Table *t, int col);
/* No text of the column, whose view is up to date, is longer than its prefix. */
bool colcache_short_texts(Table *t, int col);
/* colcache_view, true only when every value is an integer and they are in
 * ascending order (ids often are): then a value is found by a binary
 * search. Checked once per table version. */
bool colcache_view_sorted(Table *t, int col, ColView *v);
/* colcache_view of n columns (at most 32) brought up to date in one pass
 * over the rows: for a query that reads every row anyway. */
bool colcache_views(Table *t, const int *cols, int n, ColView *out);
/* After a bulk load of a table with vectors: the copies of its number
 * columns, made now on all cores in one pass over the rows, so that the
 * first filtered search does not wait for them (vclusters.c). */
void colcache_loaded(Table *t);
/* Area first_use, method ahead: the copies of t's number and text columns
 * (8 at most), made on this thread a few blocks at a time while nobody
 * waits; stop (may be NULL) is asked between them and ends the work when
 * it says true (what is made stays). True when all are up to date, or will
 * not be made (too large, no memory). */
bool colcache_ahead(Table *t, bool (*stop)(void *), void *ud);
/* colcache_view only when that reads few rows: the copy is up to date,
 * or calls without a change of the table in between have wanted it for an
 * eighth of the rows (then it is brought up to date); false otherwise
 * (nothing read). For lookups that touch a part of
 * the table: a table that changes between them never pays a full sync. */
bool colcache_view_cheap(Table *t, int col, size_t rows, ColView *v);

/* What a copy keeps of a value: its kind (0 NULL, 1 integer, 2 real, 3
 * other, 4 text) and in *iv the integer, the real's bits or the text's
 * prefix. */
static inline uint8_t colcache_kind(Value v, int64_t *iv) {
    *iv = 0;
    switch (v.type) {
    case VT_NULL: return 0;
    case VT_INT: *iv = v.u.i; return 1;
    case VT_REAL: memcpy(iv, &v.u.r, sizeof(double)); return 2;
    case VT_TEXT: *iv = (int64_t)text_prefix(v.u.s, v.n); return 4;
    default: return 3;
    }
}

/* For slice, a pointer into the positions of one of t's column indexes
 * (colidx_equal / colidx_range), column col's values in that index's order
 * from the slice on (ordcopy.c): entry i belongs to row slice[i]. Made when
 * wanted again at one table version for an eighth of the rows in all (rows:
 * the slice's length). With sums, also the running sums of a column that
 * holds only integers and NULLs (else sum stays NULL): entries a up to b
 * add up to sum[b] - sum[a], nulls[b] - nulls[a] of them are NULL (nulls
 * NULL: none is). 1 there it is, 0 not yet, -1 no slice of an index. */
typedef struct OrdView {
    const uint8_t *kind;
    const int64_t *iv;
    const int64_t *sum;
    const uint32_t *nulls;
} OrdView;
int colcache_ordered(Table *t, int col, const uint32_t *slice, size_t rows, bool sums, OrdView *out);
/* The copy in table order if it is up to date; nothing is read. */
bool colcache_view_fresh(Table *t, int col, ColView *v);

struct ColCache;
void colcache_free_all(struct ColCache *first); /* (a set's list) */
struct ColCache *colcache_joined(struct ColCache *c, struct ColCache *rest); /* (one with the copy c in front) */

#endif
