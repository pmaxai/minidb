/* Settings of the run (SPEC stage 11): the vector search recall target.
 * Process-wide, not stored in the database file. */
#ifndef MINIDB_PRAGMA_H
#define MINIDB_PRAGMA_H

#include <stdbool.h>

/* The recall target r, 0.5 ≤ r ≤ 1 (1 = exact): MINIDB_VECTOR_RECALL at
 * start, else 0.95, until PRAGMA vector_recall = r changes it. */
double vector_recall(void);
void vector_recall_set(double r);
/* r as the plan and PRAGMA show it ("0.95", "1 (exact)"), into buf. */
const char *vector_recall_text(char *buf, int len);

struct PragmaStmt;
/* PRAGMA integrity_check (needs the file; the others do not). */
bool pragma_is_check(const struct PragmaStmt *pr);
/* … or one that lists the schema (table_info etc.): both read the file. */
bool pragma_reads(const struct PragmaStmt *pr);

/* pragma_settings.c: user_version, journal_mode and the like (*known: is it
 * one of them?); whether its
 * value is kept in the database, and whether it writes it; whether PRAGMA
 * query_only = 1 holds. */
struct Db;
struct DbError;
struct Output;
bool pragma_setting(struct Db *db, const struct PragmaStmt *pr, struct Output *out, struct DbError *err, bool *known);
bool pragma_stored(const struct PragmaStmt *pr);
bool pragma_stores(const struct PragmaStmt *pr);
bool pragma_query_only(const struct Db *db);
/* PRAGMA writable_schema = ON: a dump is being loaded (restore.h). */
bool pragma_restoring(const struct Db *db);

/* PRAGMA table_info's rows (cid, name, type, notnull, dflt_value, pk) for
 * table or view name (NULL: none), each to emit; also the table function
 * pragma_table_info. Rows have a 7th value, hidden (table_xinfo: with
 * xinfo the generated columns are listed too). */
struct Db;
struct DbError;
struct Value;
bool pragma_table_info_rows(struct Db *db, const char *name, bool xinfo,
                            void (*emit)(void *ud, const struct Value *row), void *ud, struct DbError *err);
/* The listing pragmas (pragma_index.c): table_info, table_xinfo,
 * index_list, index_info, index_xinfo, table_list, database_list; their kind for a name (-1: none), column names, and rows
 * for the argument (a table or index name; NULL: none). */
#include <stddef.h>
int pragma_list_kind(const char *name, size_t n);
bool pragma_list_alone(int kind); /* table_list, database_list: they need no argument */
const char *const *pragma_list_cols(int kind, int *ncols);
bool pragma_list_rows(struct Db *db, int kind, const char *arg, void (*emit)(void *ud, const struct Value *row),
                      void *ud, struct DbError *err);

/* integrity.c: a line per NOT NULL column of t with NULLs, and per unique
 * index with equal entries, as SQLite words them. */
struct StrBuf;
struct Table;
void integrity_of_rows(struct Db *db, struct Table *t, struct StrBuf *out);

#endif
