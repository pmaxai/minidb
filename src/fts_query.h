/* Full-text query strings of `name MATCH 'query'` (stage 8, SQLite FTS5
 * syntax, fts5.html "Full-text Query Syntax"), parsed into a tree:
 *
 *   or    := and (OR and)*            operators only in upper case
 *   and   := not (AND not)*
 *   not   := prim (NOT prim)*         binary only, left to right
 *   prim  := ( or ) | colset : ( or ) | cnear+     (cnear+ = implicit AND)
 *   cnear := [colset :] near
 *   near  := [^] phrase | NEAR ( phrase+ [, N] )
 *   phrase:= word [*] (+ word [*])*   word = bareword or "string" ("" = ")
 *   colset:= [-] col | [-] { col+ }
 *
 * Checked against SQLite: implicit AND binds tighter than NOT, NOT than
 * AND (equivalent to left to right), AND than OR; `(a) b` is an error.
 * Each word is run through the table's tokenizer; '*' makes the last
 * token of its word a prefix.
 *
 * Ownership: the tree and its strings live in the arena given to
 * fts_query_parse. */
#ifndef MINIDB_FTS_QUERY_H
#define MINIDB_FTS_QUERY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "arena.h"
#include "error.h"
#include "fts.h"

typedef struct FqTerm {
    const char *text;  /* folded token */
    size_t len;
    bool prefix;       /* matches every token starting with text */
    /* the term as ids of a posting index (fts_index_resolve), valid while
     * serial is the index's: one id (FQ_ID_ANY: every token), or for a
     * prefix the set bits[0..nbits) */
    uint64_t serial;
    uint32_t id, nbits;
    const uint64_t *bits;
} FqTerm;

#define FQ_ID_NONE UINT32_MAX
#define FQ_ID_ANY (UINT32_MAX - 1)

/* Does the resolved term match the token with this id? */
static inline bool fq_term_has(const FqTerm *t, uint32_t id) {
    if (t->bits) return id < t->nbits && (t->bits[id >> 6] >> (id & 63)) & 1;
    return id == t->id || t->id == FQ_ID_ANY;
}

typedef struct FqPhrase {
    FqTerm *terms;
    int nterms;        /* 0: the phrase matches nothing */
    /* fts_index_phrase's last answer (rows in the statement arena) and
     * the index state it was for (FtsIndex serial; 0 = none) */
    uint64_t cserial;
    const void *cix;
    const uint32_t *cpos;
    size_t cn;
    bool call;
} FqPhrase;

typedef enum { FQ_PHRASE, FQ_AND, FQ_OR, FQ_NOT } FqKind;

typedef struct FqNode {
    FqKind kind;
    struct FqNode *l, *r;   /* FQ_AND / FQ_OR / FQ_NOT (l and not r) */
    /* FQ_PHRASE: one phrase, or NEAR(p1 … pn, near) when nphrases > 1
     * or near >= 0 */
    FqPhrase *phrases;
    int nphrases;
    int near;               /* -1 = not a NEAR group */
    bool caret;             /* ^: must start a column */
    bool *cols;             /* columns it may match in (ncols); NULL = all */
} FqNode;

/* Parses q[0..len) for fts table t. NULL with err set: syntax_error
 * ("expected …, found …" hint) or no_such_column (column filter); the
 * error position is off (the query's position in the statement). */
FqNode *fts_query_parse(Arena *a, const char *q, size_t len, const Table *t, uint32_t off, DbError *err);

/* The tree as text, e.g. (AND "a" (OR "b c*" {x}"d")), for tests. */
void fts_query_dump(const FqNode *n, const Table *t, char *buf, size_t cap);

/* A copy of q whose phrases match in column col only (`col MATCH q`),
 * in a (the copy shares the phrases' terms). */
FqNode *fts_query_restrict(Arena *a, const FqNode *q, int ncols, int col);

#endif
