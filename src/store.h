/* Store: maps the in-memory catalogs to the page file, which several
 * processes may use at once (docs/STORAGE.md).
 *
 * The root record of a file generation is the branch list; a branch's
 * catalog record (catrec.h) names each table's row tree; rows live in
 * B+trees keyed by rowid. A statement (or transaction) works on one
 * generation: store_begin brings the branch list and the current
 * branch's catalog up to it, a table's rows are read when a statement
 * first uses it (db_table), and only the leaves that changed when other
 * processes committed in between (store_load.c). A commit writes the rows
 * each changed table noted (Table.log), its catalog record and the root
 * record as the next generation.
 *
 * Ownership: the Db owns its Pager (db->pager, closed by store_close). */
#ifndef MINIDB_STORE_H
#define MINIDB_STORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "error.h"

typedef struct Db Db;
struct Table;
struct Arena;
struct Branch;

/* Opens db->path and reads the branch list. false with a message. */
bool store_open(Db *db, char *errbuf, size_t errlen);
void store_close(Db *db);

/* Before a statement that reads (or writes) the database: outside a
 * transaction it will see the newest committed state; in a transaction
 * the state of its first statement. A writing statement takes the write
 * lock (kept until the transaction ends). False with err set:
 * database_busy, write_conflict, or a file that cannot be read. */
bool store_begin(Db *db, bool write, uint32_t off, DbError *err);
/* After the statement: outside a transaction, lets go of the lock. The
 * generation read stays pinned until store_idle (or a newer one). */
void store_end(Db *db);
void store_idle(Db *db);
/* After USE BRANCH: the new current branch's catalog. */
bool store_catalog(Db *db);

/* The table named so in the current branch with its rows read and up to
 * date; NULL if there is none, or if the file is damaged
 * (db->load_failed). */
struct Table *db_table(Db *db, const char *name);
/* db_table for a name written with a schema (main.t / temp.t:
 * FromItem.schema 'm' / 't', 0 none): NULL when the table is in the
 * other one; schema_prefix gives "main." / "temp." / "" for messages. */
struct Table *db_table_in(Db *db, const char *name, char schema);
/* … as it is defined: its rows may not be read yet. */
struct Table *table_def_in(Db *db, const char *name, char schema);
bool schema_mismatch(const struct Table *t, char schema);
const char *schema_prefix(char schema);
bool store_ready(Db *db, struct Table *t);
bool store_table_ready(const struct Table *t);
/* Is what the session has in memory all of the current branch as the file
 * has it now: its catalog, the rows of every table, no newer commit of
 * another process? (Always true without a file.) */
bool store_all_ready(const Db *db);
/* The same, but the rows of tables may still be in the file, which stays as
 * it is for db (pinned) while nothing runs in it: sessions that only read
 * (exec.h) may read there, too. */
bool store_all_steady(Db *db);
/* The rows of t, also when they were not read yet. */
uint64_t store_count(Db *db, struct Table *t);

/* For a table whose rows are not in memory: a table with its definition
 * (not in the catalog; owned by db, good until the next call) holding just
 * the row with this rowid, read by one descent. NULL if the file is
 * damaged. */
struct Table *store_point(Db *db, struct Table *t, int64_t rowid);

/* Makes the changes since the last commit durable (no-op without a file
 * or when nothing changed). false with err set if writing failed: then
 * call store_reset when the statement is over. */
bool store_commit(Db *db, DbError *err);
/* Forgets changes since the last commit (ROLLBACK). */
void store_forget(Db *db);
/* Drops every table in memory: the next statement reads them again as
 * they are in the file (after a commit that could not be written). */
void store_reset(Db *db);

/* ---- indexes stored in the file (catrec.h) ---- */
struct DirEntry;
/* The data of index seq of t in the file, NULL if there is none (or none
 * for this state). Its pages may be read while store_pin_view holds. */
const struct DirEntry *store_index(const Db *db, const struct Table *t, uint64_t seq);
/* colidx_load.c: t was just read from the file, nobody else sees it yet:
 * its column indexes from their stored data. */
void store_load_indexes(Db *db, struct Table *t);
/* Keeps the pages of the generation the session is at (pinned until the
 * statement ends, or longer); false when a newer one is already there. */
bool store_pin_view(Db *db);
/* Calls row for the rows of t in the file that may have changed since
 * generation gen (ascending rowids); false: more than max of them, or
 * damaged. row returning false stops too. */
bool store_changed_rows(Db *db, const struct Table *t, uint64_t gen, size_t max,
                        bool (*row)(void *ud, int64_t rowid, const uint8_t *data, uint32_t len), void *ud);
/* So many of them are looked at next to the data of an index in the file. */
static inline size_t store_index_age(uint64_t rows) { return (size_t)(rows / 16) + 1000; }
/* Are there so many that looking them up costs as much as reading a part of
 * the table? A lookup that failed for that has the index made
 * (Db.index_built), and store_save_indexes then writes all that are half as
 * old. */
bool store_index_old(Db *db, const struct Table *t, const struct DirEntry *e);
/* The same, and keep for the runs of rows between them that are as they
 * were (how many, the last one's rowid; in rowid order with the others). */
bool store_delta_rows(Db *db, const struct Table *t, uint64_t gen, size_t max,
                      bool (*row)(void *ud, int64_t rowid, const uint8_t *data, uint32_t len),
                      bool (*keep)(void *ud, uint64_t rows, int64_t max_rowid), void *ud);
/* After a statement that built an index the file does not have yet: tries
 * to store it (not when somebody else writes; stop, if not NULL, can make
 * it give up: then again the next time). */
void store_save_indexes(Db *db, bool (*stop)(void *ud), void *ud);

/* ---- shared with hub.c ---- */
struct Pager;
struct PagerView;
struct Catalog;
#define NO_CATALOG UINT64_MAX /* Branch.mem_gen: nothing read yet */
/* The branch list of a generation: new Branch objects without tables
 * (malloc'd array of n); NULL if damaged. */
struct Branch **store_root_branches(const struct PagerView *v, size_t *n, uint64_t *next_uid);
/* from's tables and vector indexes in memory move to b. */
void store_branch_adopt(struct Branch *b, struct Branch *from);
/* Brings b's tables (b->cat; without rows) and vector indexes up to its
 * catalog record. Tables that others hold are not changed: b gets new
 * versions of them. */
bool store_load_branch(struct Pager *p, const struct PagerView *v, struct Branch *b);
void store_name_tables(struct Catalog *cat, uint64_t *next_uid);
int store_busy_timeout(void); /* ms */
/* Errors database_busy, write_conflict; return false. */
bool store_busy(uint32_t off, DbError *err);
bool store_conflict(uint32_t off, DbError *err);

/* CREATE BRANCH b (new, not in the list yet) from db->branches[from], and
 * DROP BRANCH of db->branches[k], as a commit of their own; the branch
 * list in memory changes with it. No-op without a file. */
bool store_branch_create(Db *db, struct Branch *b, size_t from, DbError *err);
bool store_branch_drop(Db *db, size_t k, DbError *err);

/* ---- store_load.c ---- */
bool store_read_rows(Db *db, struct Table *t);
/* … would it do so on several cores (if this thread may use them)? */
bool store_read_splits(const struct Table *t);

/* ---- store_check.c ---- */
/* PRAGMA integrity_check (write lock held): appends one line per problem
 * to sb, at most max: damaged trees, pages in use twice, or neither in
 * use nor free. */
struct StrBuf;
void store_check(Db *db, struct StrBuf *sb, int max);

#endif
