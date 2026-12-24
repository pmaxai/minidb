/* Keyword search tables (stage 8, SQLite FTS5 compatible): CREATE VIRTUAL
 * TABLE name USING fts5(col [UNINDEXED], … [, tokenize = '…'] [, prefix
 * = '…']). An fts5 table is an ordinary Table (rows, rowid, INSERT /
 * UPDATE / DELETE as usual; columns untyped, values kept as given) plus
 * Table.fts. MATCH, bm25/rank and highlight come next (docs/FTS.md).
 *
 * Ownership: Table.fts is owned by its Table (table_free calls
 * fts_table_free; table_clone calls fts_table_clone). */
#ifndef MINIDB_FTS_H
#define MINIDB_FTS_H

#include <stdbool.h>

#include "ast.h"
#include "catalog.h"
#include "error.h"
#include "fts_tokenize.h"

typedef struct FtsTable {
    char *sql;          /* CREATE VIRTUAL TABLE text, as SQLite stores it */
    size_t name_len;    /* bytes of the table name in sql (after the prefix) */
    char **tok_argv;    /* tokenize words (default: "unicode61") */
    int tok_argc;
    FtsTokenizer *tok;
    bool *unindexed;    /* per column */
    int ncols;
    /* content = 'table' (external content: the text is another table's; ""
     * = contentless), else NULL; content_rowid = 'column'. The rows here
     * are copies all the same: what INSERTs (of triggers) and the commands
     * 'rebuild', 'delete' and 'delete-all' make of them (fts_command.c). */
    char *content, *content_rowid;
    /* INSERT INTO t(t, rank) VALUES ('rank', 'bm25(10.0, 5.0)'): that text,
     * and its weight per column; else NULL */
    char *rank;
    double *rank_w;
} FtsTable;

/* Checks the module and its arguments, adds the columns to t and sets
 * t->fts. False with err set (t may have some columns then; the caller
 * drops it). loading: t comes from a file and has its columns already
 * (they must match). */
bool fts_table_create(Table *t, const CreateTable *c, bool loading, DbError *err);
FtsTable *fts_table_clone(const FtsTable *f);
/* The rank function (FtsTable.rank). False: not bm25() with numbers. */
bool fts_table_rank(FtsTable *f, const char *text);
/* The weights in such a text, one for each of ncols columns. */
bool fts_rank_weights(const char *text, int ncols, double *w);
/* ALTER TABLE … RENAME TO: the name in sql becomes "new_name". */
void fts_table_rename(FtsTable *f, const char *new_name);
/* The error for statements an fts5 table refuses (CREATE INDEX, ADD
 * COLUMN, …): what is a verb phrase, e.g. "indexed". Returns false. */
bool fts_refuse(const Table *t, const char *what, uint32_t off, DbError *err);
void fts_table_free(FtsTable *f);

#endif
