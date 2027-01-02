/* Executor internals shared by exec.c (statements), dml_*.c, bind.c (names),
 * select.c (SELECT pipeline), tablefunc.c (FROM functions) and vindex.c
 * (vector indexes). Not for use outside the executor.
 *
 * Ownership: Db owns the catalog, the vector indexes (VecIndex, malloc'd,
 * freed by vindex_free_all) and the statement arena. Everything built
 * while running one statement lives in db->stmt_arena unless it is stored
 * in a table; temporary tables (table functions, system tables) go to
 * db->temps and are freed by db_execute when the statement ends. */
#ifndef MINIDB_EXEC_INT_H
#define MINIDB_EXEC_INT_H

#include "aggregate.h"
#include "ast.h"
#include "catalog.h"
#include "rowflags.h"
#include "rowmem.h"
#include "error.h"
#include "exec.h"
#include "eval.h"
#include "hashmap.h"
#include "methods.h"
#include "output.h"
#include "pager.h"
#include "util.h"
#include "vector.h"

/* Commits of waiting statements written together (commits.h). */
typedef struct HeldAnswer {
    size_t from;   /* where its line begins in CommitGroup.lines */
    int line, col; /* its statement began there */
    bool changed;  /* it is durable once the group is written */
} HeldAnswer;
typedef struct CommitGroup {
    bool more;     /* another INSERT, UPDATE or DELETE waits in memory */
    bool open;     /* changes wait for their commit; Db.locked stays */
    int64_t start; /* of the running statement, … */
    int64_t since; /* … of the group's first (us) */
    StrBuf lines;  /* the answers held back */
    VEC(HeldAnswer) held;
} CommitGroup;

/* A stand-in (cold.c). */
struct ColdTable;

enum { SETTINGS_MOST = 32 };
typedef struct SessionSetting { /* PRAGMA … = v (pragma_settings.c) */
    int64_t v;
    bool set;
} SessionSetting;
/* A table named so is the engine's own: nothing lists it. */
#define HIDDEN_NAME "\x01"
static inline bool is_hidden_name(const char *n) { return n[0] == HIDDEN_NAME[0]; }

struct Db {
    char *path;       /* NULL for an in-memory database */
    Catalog catalog;
    HashMap vindexes; /* name (case-insensitive) → VecIndex* */
    Arena stmt_arena;
    Arena run_arena;   /* what one run of a correlated subquery needs, … */
    Arena term_arena;  /* the values made while one condition of a join is tested (joinplan.c) */
    const struct Select *rerun; /* … this one's, which is about to run again (subquery.c run_sub) */
    struct Trig *trig; /* triggers, parsed (trigger.c; NULL: none yet) */
    uint64_t restore_from; /* Table.seq of what a dump being loaded makes: from here on (restore.c) */
    bool temp_used;     /* there has been a TEMP object: PRAGMA database_list has a line temp */
    bool temp_triggers; /* there may be TEMP triggers on stored tables (temp.h) */
    struct FkState *fk; /* PRAGMA foreign_keys (fkey.c; NULL: never on) */
    struct BoundPaths *xpaths; /* indexes on expressions and the like bound by the running statement (xvals.c, in stmt_arena) */
    VEC(Table *) temps; /* temporary tables of the running statement,
                           freed when it ends (rows may point into them) */
    VEC(Cte *) ctes;    /* WITH tables in scope (innermost last) */
    const struct Table *changing; /* … this one's do now: no set of its values is kept, nor a view of it (item_reads_changing) */
    bool rows_first;    /* … and SQLite finds all rows to change first, in a pass of its own */
    bool steady;        /* no table is replaced by another version of it, though its rows may change (update_rows) */
    bool memo;          /* a query runs that nothing changes the data of: memo.c may keep subqueries' results */
    int dry;            /* > 0: dry run of a subquery that never ran, to report
                           its binding errors as SQLite does at prepare: scans
                           yield no rows, nothing is cached (select.c) */
    /* open transaction (txn.c): the catalog and vector indexes as of BEGIN
     * (level 1), and the savepoints on top (levels 2.. as savepoints[1..];
     * savepoints[0] is level 1: BEGIN's, or the SAVEPOINT that began it) */
    bool in_txn;
    SessionSetting settings[SETTINGS_MOST]; /* pragma_settings.c */
    uint64_t runs;      /* statements and queries run so far, a subquery each time */
    uint64_t ddl;       /* statements so far that may have changed the schema (or the branch) */
    bool partial;       /* the failed statement (OR FAIL) left changes that stay */
    OnConflict failed;  /* what the broken constraint asked for (FAIL, ROLLBACK …) */
    /* last_insert_rowid(), changes(), total_changes() (func_conn.c) */
    int64_t last_insert_rowid;
    int64_t stored_rowid; /* of the last row stored (last_insert_rowid but for WITHOUT ROWID tables and UPDATEs) */
    int64_t last_changes;
    int64_t total_changes;
    HashMap snap_tables;   /* name → Table* (shared with the catalog until copied) */
    HashMap snap_vindexes; /* name → copy of each VecIndex */
    VEC(struct Savepoint *) savepoints;
    struct RetRows *ret; /* RETURNING: the statement's changed rows are kept here */
    /* the file (store.c); pager NULL for an in-memory database */
    struct Pager *pager;
    struct PagerView view;        /* the generation the running statement or
                                     transaction reads (its root record is
                                     the branch list) */
    uint64_t branches_gen;        /* view generation the branch list below is from */
    uint64_t next_uid;            /* next table or branch identity in the file */
    bool pinned;                  /* view.gen is pinned (pin_gen) */
    uint64_t pin_gen;
    bool locked;                  /* this session holds the write lock */
    bool snap_fixed;              /* the open transaction has read or written: its view stays */
    struct Hub *hub;              /* the server's shared state (hub.h), else NULL */
    uint64_t hub_seq;             /* … the state of it this session's catalog is, */
    uint64_t hub_list;            /* the state its branch list is from, */
    struct Branch *hub_branch;    /* the state's object of the current branch, */
    uint64_t hub_epoch;           /* and Hub.epoch then */
    struct Session *session;      /* its line in minidb_sessions */
    bool may_defer, deferred;     /* the answer to a commit may wait elsewhere; it does (hub.h); */
    int answer_line, answer_col;  /* its statement began there */
    bool implicit_txn;            /* in_txn only for the running statement (hub.h) */
    bool branch_gone;             /* another process dropped the current branch */
    struct Table *point;          /* one row of table point_uid (store_point); owned */
    uint64_t point_uid;
    VEC(struct ColdTable) colds;  /* stand-ins for tables not read yet (cold.h) */
    uint64_t cold_uses;           /* … taken so far */
    int reading;                  /* … whose rows other threads read ahead of the query (cold_stream.c) */
    VEC(struct SubHeap *) sub_groups; /* of the running statement (subgroups.c, subranges.c) */
    int64_t give_up;              /* joins stop with an error at this time (pipeline_now; 0: never): sub_run_all */
    bool all_ready;               /* every table of the current branch has its rows as of view */
    bool dirty;                   /* changes since the last commit */
    CommitGroup group;            /* commits.h */
    RowBulk bulk;                 /* the rows of INSERTs of many rows */
    RowFlags flags;               /* rows matched and deleted by the running statement */
    InputLeft (*left)(void *ud);  /* db_set_left */
    void *left_ud;
    char *loaded;                 /* the table with vectors that an INSERT went to (malloc'd; else NULL), … */
    char *behind;                 /* one with rows that its vector indexes do not have yet, maybe (vectors_idle) */
    bool behind_bulk;             /* … a bulk load went to it since (index_numbers idle measures after those only) */
    size_t loaded_rows;           /* … and how many (vectors_loaded) */
    bool index_built;             /* an index was made that the file does not have (store_save_indexes) */
    int64_t copies_at;            /* total_changes when the column copies were last made ahead (db_idle) */
    struct IvfFile *ivf_file;     /* what searches of cold tables read last (vec_cold.c), … */
    uint64_t ivf_file_uid;        /* … of the index data with this uid */
    struct FileNears *nears;      /* the nearest rows that the last search without an index found there (filenear.h) */
    uint64_t new_defs;            /* table_for_def */
    bool parts;                   /* the catalog has stand-ins that a transaction keeps, maybe (cold_txn.c) */
    Table *part_file;             /* … the table in the file, for one that is written to now */
    const struct Stmt *noted;     /* its foreign keys are looked at at its end: its stand-in is made in its savepoint (cold_write_noted) */
    bool (*stop)(void *ud);       /* store_save_indexes: give up? */
    void *stop_ud;
    struct FtsFile *fts_file;     /* the same for keyword indexes (fts_cold.c) */
    uint64_t fts_file_uid;
    bool load_failed;             /* the file is damaged: a table could not be read */
    /* the file given could not be opened (db_open_failed): every
     * statement answers internal_error with this message; owned */
    char *open_error;
    /* EXPLAIN QUERY PLAN: while set, access-path decisions are noted here
     * (strings in the statement arena; plan_note) */
    VEC(const char *) *plan;
    /* branches (branch.c): branches.items[0] is main; the current one's
     * tables and vector indexes are catalog and vindexes above */
    VEC(struct Branch *) branches;
    size_t cur_branch;
    /* a session that only reads, beside the main one (exec.h "Sessions
     * that only read"); need_serial: the running statement is not for it */
    bool reader, need_serial;
    bool table_wanted;            /* … because it needs all of a large table that is in the file */
    const Db *main;               /* … that one, if tables of it are still in its file, which the reader reads, too */
};

/* Do other threads work with the tables of this session at the same time (a
 * server's sessions, those that only read)? */
static inline bool db_shares(const Db *db) { return db->hub || db->reader; }

/* In a session that only reads: the running statement must be given back
 * (true, with an error set that ends it). Else false. */
bool db_serial_only(Db *db, DbError *err, uint32_t off);

/* Tables whose rows left rowid order get it back (exec.c). */
void db_sort_tables(Db *db);
/* RAISE() (trigger.c): sets the error that ends the trigger; false. */
bool trig_raise(Db *db, const Value *argv, int argc, DbError *err);

/* EXPLAIN QUERY PLAN (exec.c): one line per decision, each text once. */
void plan_note(Db *db, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

/* ---- txn.c ---- */
/* BEGIN/COMMIT/ROLLBACK. In a transaction a table is copied (rows shared,
 * see Row.refs) before its first change; ROLLBACK restores the tables as
 * of BEGIN. Outside transactions statements change tables in place
 * (each statement is atomic by building everything before storing). */
bool exec_txn(Db *db, StmtKind kind, uint32_t off, Output *out, DbError *err);
/* SAVEPOINT name / RELEASE name / ROLLBACK TO name (st->sp_name). */
bool exec_savepoint(Db *db, const Stmt *st, Output *out, DbError *err);
/* A table created by this statement: written in place for the rest of
 * the savepoint level (txn_level). */
void txn_mark_new(Db *db, Table *t);
/* The table to change: t itself, or its transaction copy. */
Table *table_for_write(Db *db, Table *t);
/* The same for a change of its definition alone: a table whose rows were not
 * read yet stays so (table_def_only: may it?). */
Table *table_for_def(Db *db, Table *t);
/* The level a transaction's changes are at now; 0: none is open. */
int txn_level(const Db *db);
bool table_def_only(const Db *db, const Table *t);
/* DROP TABLE: frees t, or keeps it for ROLLBACK. */
void txn_drop_table(Db *db, Table *t);
void txn_end(Db *db, bool commit);
/* The open transaction has done nothing yet and the catalog was brought up
 * to date (store_begin): its BEGIN state is the catalog as it is now. */
void txn_resnap(Db *db);

/* ---- branch.c ---- */
/* A branch other than the current one keeps its tables (Table.rows shared
 * with other branches through Row.refs; rows are immutable) and vector
 * indexes here, owned by the Branch. The current branch's live in
 * Db.catalog / Db.vindexes, and its tables/vindexes fields are empty. */
typedef struct Branch {
    int refs;         /* holders (hub.c; else 1) */
    char *name;
    char *parent;     /* NULL for main */
    Catalog cat;
    HashMap vindexes;
    /* in a file (store.c): */
    uint64_t uid;      /* identity in the file, never reused */
    uint64_t fork_gen; /* pages written up to this generation may be shared
                          with other branches */
    uint32_t cat_root; /* its catalog record: first page of the chain (0 = */
    uint64_t cat_gen;  /* empty), the generation that wrote it, its length */
    uint32_t cat_len;
    uint64_t mem_gen;  /* cat_gen of the catalog the tables in memory are from
                          (NO_CATALOG: none read yet) */
    /* the row trees in the catalog record of generation trees_gen (store.c) */
    struct DirEntry *trees;
    size_t ntrees;
    uint64_t trees_gen;
} Branch;

/* b's row trees and indexes, *n of them; NULL: not read yet. (Another
 * session may set them now: trees_gen comes last, store_set_trees.) */
static inline const struct DirEntry *branch_trees(const Branch *b, size_t *n) {
    if (__atomic_load_n(&b->trees_gen, __ATOMIC_ACQUIRE) != b->cat_gen) return NULL;
    *n = __atomic_load_n(&b->ntrees, __ATOMIC_RELAXED);
    return __atomic_load_n(&b->trees, __ATOMIC_RELAXED);
}
void branch_init(Db *db);      /* creates main (current) */
/* A new empty branch object (not in the list), and freeing one. */
Branch *branch_new(const char *name, const char *parent);
void branch_free(Branch *b);
/* The index of a branch by name, -1 if there is none. */
long branch_find(const Db *db, const char *name);
void branch_free_all(Db *db);  /* frees every branch but the current one's tables */
bool exec_branch(Db *db, const Stmt *st, Output *out, DbError *err);
/* USE BRANCH name (also --branch). false with err set if unknown. */
bool branch_use(Db *db, const char *name, uint32_t off, DbError *err);
const char *branch_current(const Db *db);
Table *branches_table(Db *db); /* minidb_branches (name, parent) */

/* ---- constraint.c ---- */
/* Constraint expressions of one table, parsed and bound for one statement
 * (they live in the statement arena). */
typedef struct Cons {
    Table *t;
    Expr **defaults;  /* per column, NULL = no DEFAULT */
    Expr **checks;    /* t->nchecks */
    Expr **gens;      /* per column: generated column expression, else NULL */
    int *gen_order, ngens; /* those columns, each after the ones it reads */
    bool *late;       /* per column: a generated one that reads the INTEGER PRIMARY KEY (NULL: none), */
                      /* computed once a new row has its number: cons_late */
    EvalCtx ctx;
    /* UPDATE: the table row each new row replaces. Rows are then checked
     * one after another as SQLite does (row i sees the new values of the
     * rows before it and the old values of the rows after it). */
    const size_t *src_rows;
    size_t done_rows; /* new rows written (UPDATE's change count), */
    int64_t done_rowid; /* … and the last one's rowid */
    bool *later;      /* RETURNING (else NULL): the new rows that a later one replaced */
    OnConflict failed; /* cons_check returned false: what the constraint asked for, */
    size_t at;         /* and the new row that broke it */
    bool taken;        /* UPDATE: a row was gone (REPLACE) when its turn came */
    /* UPDATE: the columns that change (keys of other columns need no check:
     * same_key, set by cons_check) */
    const bool *changed;
    bool *same_key;
    int64_t auto_max;  /* the largest rowid ever, also of new rows that are ignored or
                        * replaced (AUTOINCREMENT counts on from there) */
    size_t *gone;      /* the table rows REPLACE deleted, by position (statement arena) */
    size_t ngone, gone_cap;
    struct NewKeys *newkeys; /* cons_check only: the keys of a big statement's rows */
    const struct LabelKeys *labels; /* INSERT or UPDATE of a WITHOUT ROWID table: what is known of the PRIMARY KEY (labels.h), else NULL */
    struct XKey *xkeys; /* unique indexes on expressions / partial (xindex.h) */
    int nxkeys;
    /* INSERT naming rowid (no INTEGER PRIMARY KEY): each new row's rowid is
     * vals[t->ncols]; NULL = the next free number */
    bool rowid_given;
} Cons;

/* rowid, oid or _rowid_ (any case). */
bool is_rowid_name(const char *n);
/* … of t: a WITHOUT ROWID table has none, but its rows are found by their
 * labels (labels.h) under a name that no statement can write. */
#define OWN_ROWID "\x01rowid"
bool names_rowid(const Table *t, const char *n);
/* Names starting with sqlite_ are not for tables, indexes and views. */
bool name_allowed(const char *name, uint32_t off, DbError *err);
/* The error for a table that is not there, or that is only made when it is
 * read (sqlite_schema …): "table x may not be <what>". False. */
bool no_table(Db *db, char schema, const char *name, uint32_t off, const char *what, DbError *err);
/* … "no such table: main.x" (or temp.x) alone, which may be in the other schema
 * (schema 's': named by a stored view or trigger, which means main). */
bool table_not_there(Db *db, char schema, const char *name, uint32_t off, DbError *err);
/* ---- view_rename.c ---- */
/* While it is set, binding notes where in the statement's text the names
 * of column col of t stand (col -1: the names of t itself; PLACE_FROM: one
 * in FROM, else a column's qualifier). */
typedef struct NameProbe {
    const Table *t;
    int col;
    bool rows; /* NEW and OLD are rows of t */
    bool read; /* only what is read, not the columns that are written */
    VEC(uint32_t) places;
} NameProbe;
#define PLACE_FROM 0x80000000u
extern _Thread_local NameProbe *name_probe;
/* What ALTER … RENAME TO says: quoted: in quotes there (then it is quoted
 * wherever it goes, as in SQLite, and else where the old name was). */
typedef struct NewName {
    const char *s;
    bool quoted;
} NewName;
void sb_new_name(StrBuf *sb, const NewName *to, bool was_quoted);
/* text with the new name at the places found. */
char *names_replaced(const char *text, NameProbe *p, const NewName *to);
/* The name at the first place, as it is written there (t.a), in the arena. */
const char *name_written(Arena *a, const char *text, NameProbe *p);
/* Before column col of t (col -1: t itself) is called something else: the views'
 * texts say so. False if a view does not bind (nothing is changed). */
bool views_rename(Db *db, const Table *t, int col, const NewName *to, DbError *err);
/* Whether every view binds; `when` goes into the error. */
bool views_bind(Db *db, const char *when, DbError *err);
bool views_exist(Db *db);
/* Whether no view reads column col of t. */
bool views_drop_ok(Db *db, const Table *t, int col, uint32_t off, DbError *err);

/* ---- ddl_check.c ---- */
/* False (with an error) for what SQLite does not take in the expressions of
 * `what`, e.g. "index expressions": subqueries and aggregates, also
 * NO_NONDET functions that are not deterministic, NO_ROWS row values,
 * NO_ROWID the rowid by that name, NO_CLOCK CURRENT_DATE …, NO_QUALIFIER t.a. */
enum { NO_NONDET = 1, NO_ROWS = 2, NO_ROWID = 4, NO_CLOCK = 8, NO_QUALIFIER = 16, SUBS_ARE_FINE = 32 };
bool expr_restricted_ok(const Expr *e, const char *what, int refuse, DbError *err);
/* Marks e's functions: reading the clock ('now', 'localtime') is an error
 * when they run ("non-deterministic use of date() in an index"). */
void expr_pure(Expr *e, enum PureUse use);
/* That error at once, where e says 'now' itself (CREATE INDEX: SQLite finds
 * it with the first row). */
bool expr_clock_ok(const Expr *e, DbError *err);
/* CREATE TABLE's expressions (CHECK, DEFAULT, generated columns), parsed
 * and bound against the new table, errors at their place in the
 * statement. */
bool create_exprs_ok(Db *db, Table *t, const CreateTable *c, DbError *err);
/* An ADD COLUMN's DEFAULT, and its value for the rows there are. */
bool added_default(bool filled, const ColumnDef *cd, Arena *a, Value *out, DbError *err);
/* The generated columns of t in an order in which each reads only ones
 * before it (order[0 … return)); *loop: a column that needs itself, else
 * -1 (then in table order from there on). */
int gen_order(const Table *t, Expr *const *gens, int *order, int *loop, Arena *a);

struct SourceList;
/* ADD COLUMN's CHECKs and generated column: the same (sl: the table with the column). */
bool added_exprs_ok(Db *db, const struct SourceList *sl, const CreateTable *c, DbError *err);
bool table_set_constraints(Table *t, const CreateTable *c, DbError *err);
bool cons_prepare(Db *db, Table *t, const struct SourceList *sl, Cons *cs, DbError *err);
/* The DEFAULT value of column col (NULL if none), before affinity. */
bool cons_default(Cons *cs, int col, Value *out);
/* Does a NULL in one of these rows become its column's DEFAULT (NOT NULL
 * with OR REPLACE)? cons_check decides so, after the rows were filled. */
bool cons_nulls_default(const Cons *cs, Value *const *rows, size_t n, OnConflict stmt);
/* … those of key k's columns take it now: where the rows of a WITHOUT ROWID
 * table go depends on them. */
bool cons_key_defaults(Cons *cs, Value *const *rows, size_t n, const TableKey *k, OnConflict stmt, uint32_t off, DbError *err);
/* The value of generated column col for a row (vals, rowid), before
 * affinity. Computed in Cons.gen_order, a generated column may read
 * others. */
bool cons_generated(Cons *cs, int col, const Value *vals, int64_t rowid, Value *out);
/* Is the number that new row vals names (if it does) an integer? */
bool cons_number_ok(const Cons *cs, const Value *vals, uint32_t off, DbError *err);
/* The generated columns of new row vals that wait for its number (rowid),
 * which vals has by now. */
bool cons_late(Cons *cs, Value *vals, int64_t rowid, uint32_t off, DbError *err);
/* Before cons_generated over n rows: computes the texts of the embed()
 * calls of generated column col for all rows at once (embed_prefetch, on
 * all cores). rowids may be NULL (then the INTEGER PRIMARY KEY or 0). Any
 * problem just skips the prefetch; cons_generated reports errors. */
void cons_embed_prefetch(Cons *cs, int col, Value *const *rows, const int64_t *rowids, size_t n);
/* embed() texts gathered over the rows of a statement, then computed
 * together (embed_prefetch: whole texts on all cores, ~2.5x the speed of
 * one text at a time), so that the embed() calls evaluated afterwards
 * copy them. embed_batch_add evaluates the texts of the embed() calls in
 * e (up to 4, with a constant model) in ctx's current row; problems skip
 * a text (the call reports them when it runs). The texts live in
 * ctx->arena; embed_batch_free frees the lists. */
enum { EMBED_BATCH_MODELS = 4 };
typedef struct EmbedBatch {
    int n;
    struct LoadedModel *m[EMBED_BATCH_MODELS];
    VEC(const char *) texts[EMBED_BATCH_MODELS];
    VEC(size_t) lens[EMBED_BATCH_MODELS];
} EmbedBatch;
void embed_batch_add(EmbedBatch *b, EvalCtx *ctx, const Expr *e);
/* Computes the gathered texts (they stay prefetched until the statement
 * ends, or until embed_batch_forget). */
void embed_batch_run(EmbedBatch *b);
void embed_batch_free(EmbedBatch *b);
/* Drops the batch's vectors from the prefetch store, then frees it. */
void embed_batch_forget(EmbedBatch *b);
/* Does e call embed() with a constant model (what EmbedBatch gathers)? */
bool embed_calls_in(const Expr *e);
/* Does generated column col read any column marked in changed[]? */
bool cons_gen_reads(const Cons *cs, int col, const bool *changed);
/* A generated column calling embed(): writes the default model's name
 * into the expression and records the model and its fingerprint. */
bool column_track_model(Column *col, uint32_t off, DbError *err);
/* model_changed unless generated column col records no model or still
 * finds its model with the same weights. */
bool cons_model_ok(const Table *t, int col, uint32_t off, DbError *err);
/* generated_column error for writing column col of t directly. */
bool generated_write_error(const Table *t, int col, uint32_t off, DbError *err);
/* Checks n new rows (vals[i], rowids[i]) before any is stored. INSERT:
 * assign = true sets rowids (INTEGER PRIMARY KEY value or next free).
 * UPDATE: rowids hold the old rowids, gone marks the rows being
 * rewritten, rowid_set = the INTEGER PRIMARY KEY column is assigned.
 * OR IGNORE sets skip[i] for dropped new rows; OR REPLACE also marks
 * clashing older rows in gone (and earlier new rows in skip). gone and
 * skip may be NULL with OC_ABORT. oc = OR … of the statement; OC_NONE:
 * each constraint's own ON CONFLICT (else ABORT). */
bool cons_check(Cons *cs, Value **vals, int64_t *rowids, size_t n, bool *gone, bool *skip, OnConflict oc,
                bool assign, bool rowid_set, uint32_t off, DbError *err);

/* NOT NULL and CHECK for one new row (cons_check does it too). Returns
 * 1 = ok, 0 = error, -1 = the row is dropped (IGNORE). REPLACE puts the
 * DEFAULT into a NULL. */
int cons_row_checks(Cons *cs, Value *vals, int64_t rowid, OnConflict oc, uint32_t off, DbError *err);

/* ---- index.c ---- */
bool exec_create_index(Db *db, IndexDef *d, Output *out, DbError *err);
/* Any index (vector or plain) with this name? */
bool index_name_used(Db *db, const char *name);
/* The table of the index called name (a vector index: vindex_table its
 * name), or NULL. */
const Table *index_table(Db *db, const char *name);
const char *vindex_table(Db *db, const char *name);
/* Drops a plain index; false if there is none with that name. */
bool drop_plain_index(Db *db, const char *name);

/* ---- bind.c ---- */
/* One table of a FROM list. With one source, an EX_COLUMN binds to the
 * table's column index (rowid: col -1, read from ctx->rowid). With several,
 * the executor builds a "wide row": each source's values followed by its
 * rowid, starting at `base`; columns bind to base + index. */
typedef struct Source {
    Table *t;
    const char *name; /* alias, else table name (for t.col) */
    int base;
    int join_base;    /* a table scanned by itself for a join (jointopk.c): 1 + its base there */
    bool *hidden;     /* per column: the right side of USING (not in *,
                         not for unqualified names); NULL = none */
    bool *merged;     /* … a bracketed join's further columns of that name: * shows them, but the name alone does not reach them */
    struct FtsMatchCache *match; /* fts5 source: its `t MATCH q` (bm25/rank) */
    const double *rank_w;        /* … FromItem.rank_w */
    const FromItem *lateral; /* a table function run again for each row of the levels before it */
    /* per column: merged by a RIGHT / FULL JOIN's USING with column
     * using_c of source using_k - 1 (0: not): the column is then SQLite's
     * coalesce(left, right) (unqualified names, *); made in arena a */
    int *using_k, *using_c;
    Arena *a;
    const char *const *from;   /* a bracketed join: per column its table's name there (Select.nest_from) */
    const unsigned char *kind; /* … and NEST_* */
    const char *indexed_by;  /* the only index its rows are to be read by ("": none; FromItem.indexed_by), or NULL */
    const struct Flat *flat; /* a folded subquery: the columns that names reach (not t's) */
    bool part;        /* a further table of one: no name reaches it */
    bool again;       /* a WITH table that was made for another FROM item: SQLite has forgotten how many rows it expects */
    bool by_name;     /* only name.column reaches it (excluded): not the rowid alone either (see hidden) */
    bool *used;       /* per column: the query names it (FromItem.used; not the rowid; what subqueries name once they are bound) */
} Source;

/* fold.c: what a subquery folded into its query shows: names and their
 * expressions, whose columns are Expr.star references. */
typedef struct Flat {
    const char *name;
    const char *const *names;
    Expr *const *cols;
    int ncols;
    Arena *a;
    Expr **shared; /* per column with a subquery in it: the expression that the places in the query itself have in common */
} Flat;
/* Folds what it can of s's FROM (once; before its tables open).
 * outer: the query around s (NULL: none), whose columns they may read. */
void fold_from(Db *db, struct Select *s, Arena *a, const EvalCtx *outer);
/* sub is what q reads, stored: does it need its order (Select.order_idle)? */
void fold_idle_order(const struct Select *q, struct Select *sub);
/* A copy of e, or NULL if something in it cannot be moved (a subquery, an
 * aggregate, a function that differs from call to call or costs much), or,
 * without `columns`, if it names a column. */
Expr *fold_copy(Db *db, Arena *a, const Expr *e, bool columns);
/* e, a copy, stands where a column of a subquery or view was named: it has
 * that column's collation (Expr.as_col; it may get a node around it). NULL: NULL. */
Expr *fold_as_column(Arena *a, Expr *e);
/* The first COLLATE in e that counts outside of it, too, or NULL. */
const Expr *fold_collate(const Expr *e);
/* push.c: the subquery sub, item it of the query that ctx runs, is told
 * which of its rows that one can use, before it runs for the first time.
 * names: its columns' as a view or WITH table lists them (nnames 0: its own);
 * sees: the WITH tables (Db.ctes) that it sees, while all that the query sees
 * are there. */
void push_into(EvalCtx *ctx, const FromItem *it, struct Select *sub, const char *const *names, int nnames, size_t sees);
/* Written alike (compound.c; a column's table may be left out on either
 * side): in one query, the same value. */
bool expr_alike(const Expr *x, const Expr *y);
/* … and both bound, on the same columns, without a random() in it: the same
 * value for the same row (having.c). */
bool expr_same(const Expr *x, const Expr *y);
/* … also with window functions in them: the same over the same window. */
bool expr_same_windows(const Expr *x, const Expr *y);
/* Column c's expression, to be bound where its name `as` (NULL: a *) stands
 * (a query `depth` levels further in than the one that reads the subquery). */
Expr *flat_column(const Flat *f, int c, const Expr *as, uint32_t off, uint32_t end, int depth);

typedef struct SourceList {
    Source *src;
    int n;
    int width;        /* values in a wide row (n > 1) */
} SourceList;

typedef struct BindScope {
    const SourceList *sl;     /* may be NULL: no columns */
    const ResultCol *aliases; /* result columns whose aliases may be used */
    int nalias;
    const EvalCtx *outer;     /* enclosing queries (ctx->scope), or NULL */
    Select *sel;              /* marked correlated on outer references */
} BindScope;

/* The first column of s from number `at` on that `name` (with a table:
 * `table.name`, also a bracketed join's rowids) reaches, or -1. */
int source_column(const Source *s, const char *table, const char *name, int at);
/* Whether `table.` names s, or a table of the bracketed join s is. */
bool source_named(const Source *s, const char *table);

/* Resolves column references against sl (may be NULL). */
bool bind_expr(Expr *e, const SourceList *sl, DbError *err);
bool bind_scoped(Expr *e, const BindScope *sc, DbError *err);
/* bindcoll.c: e, whose operands are bound, gets its collation (Expr.coll, has_coll). */
void bind_collation(Expr *e);
/* The column (of source k) that e names in the nearest query that has one,
 * from o on outwards, *depth 1 for o itself; false: none, or several. */
bool bind_find_outer(const EvalCtx *o, Expr *e, int *depth, int *k, int *c);
/* A copy of x, a bound result of the query o itself, that binds there again to
 * the same, whatever the results are called; NULL: it
 * has subqueries, aggregates or windows. */
Expr *bind_result_again(const Expr *x, const EvalCtx *o);
/* Adds "columns of t: a, b, ..." as the error hint. */
void column_list_hint(DbError *err, const Table *t, const char *want);
void source_list_hint(DbError *err, const Source *s, const char *want);
/* "did you mean …? tables: …" for an unknown table name. */
void table_list_hint(Db *db, DbError *err, const char *want);

typedef struct RowSink RowSink;

/* ---- sources.c, scan.c ---- */
/* Collects a query result into a new temporary table (in db->temps). */
typedef struct TableSink {
    Db *db;
    Table *t;
    const Cte *cte;   /* column names from the CTE, if it lists them */
    bool same_names;  /* columns of one name keep it (a bracketed join) */
    bool reals;       /* it has columns of affinity REAL */
    bool blank;       /* nobody reads its columns: one row stands for all */
    Value *as_reals;
    RowBulk rows;     /* (row_bulk_end once the query has run) */
} TableSink;
/* A row for t, whose integers in columns of affinity REAL are reals: SQLite
 * reads them so from a subquery (that a compound has given some). vals
 * itself, or a copy in *buf (NULL: allocated in a). */
const Value *as_reals(const Table *t, const Value *vals, Value **buf, Arena *a);
/* The name of t's next column: want, with ":1", ":2" … if t has it. */
const char *unique_column_name(const Table *t, const char *want, Arena *a);
bool table_sink_begin(RowSink *k, int ncols, const char *const *names);
bool table_sink_row(RowSink *k, const Value *vals);

/* Opens the FROM tables of s (temporary ones go to db->temps), turns USING
 * into ON conditions and binds the ON conditions. */
bool build_sources(Db *db, Select *s, SourceList *sl, EvalCtx *ctx);
/* dml_self.c: item it of s reads the table an UPDATE is changing row by row,
 * and in every run of s anew. */
bool item_reads_changing(Db *db, const Select *s, const FromItem *it);

/* Iterates over the rows of a FROM list, setting ctx->row (and ctx->rowid
 * with one source). With several sources ctx->row is one shared wide-row
 * buffer that the next call overwrites: copy it to keep it. No FROM gives
 * exactly one row. */
typedef struct LevelPath LevelPath; /* access.c */
typedef struct FillCols {
    int n, col[];
} FillCols;

typedef struct Scan {
    const SourceList *sl;
    const FromItem *items;
    EvalCtx *ctx;
    Value *wide;
    long *pos;
    bool *matched;
    size_t next;      /* one source: next row index */
    size_t cur;       /* one source: index of the row scan_next returned */
    size_t end;       /* one source: stop before this index (narrowed scans) */
    bool narrowed;
    bool exact;         /* one source: every row the narrowed scan yields passes WHERE (no need to test it);
                         * set per row when they come from column copies (cc_on) */
    const uint32_t *ix; /* one source: visit only these row positions (index lookup) */
    size_t ix_n;
    const int *ix_key;  /* ix comes in this index order (ix_nkey columns, then rowid) */
    int ix_nkey, ix_neq; /* … the first ix_neq columns have one value */
    bool picked;        /* one source: narrowed by scan_pick (ixpick.c), */
    bool by_own;        /* … by an index that SQLite does not have; */
    bool in_order;      /* … the order of the rows matters (UPDATE OR IGNORE): the index is built if it is not there yet */
    bool by_plan;       /* … covering.c: its rows come in the order of SQLite's index */
    bool as_asked;      /* covering.c: its rows come in the order of ORDER BY, by SQLite's index */
    bool loops_asked;   /* … those of SQLite's plan do, also of a join */
    bool one_value;     /* … scan_order_index: WHERE gives all terms one value, any order will do */
    bool only_used;     /* … scan_order_index: only an index that also finds the rows by conditions, few or all that pass */
    size_t note_at;     /* … EXPLAIN's line of it */
    const struct XPath *xp; /* … by an index on expressions, a collated or a partial one (NULL: not) */
    bool xp_desc;       /* … by one with DESC items, and they stand in its order */
    int order_col;      /* one source: ix is an index that starts with this column, for ORDER BY (-1 = not) */
    bool reverse;       /* one source: yield the rows last to first (ORDER BY … DESC) */
    bool changes;       /* for joincost.c: the rows are to be updated (SQLite walks no index for that) */
    bool covering;      /* scanned in a covering index's order (covering.c scan_covering) */
    bool rev0;          /* joins: the outermost table's rows last to first (scan_join_by) */
    int cover_src;      /* joins: the outermost source walked in cover_ix order (-1 = none), rev0: from its end */
    const uint32_t *cover_ix;
    size_t cover_n;
    size_t rev_lo, rev_hi; /* reverse without ix: positions [rev_lo, rev_hi) */
    LevelPath *paths;   /* joins: per level, how it finds its rows (NULL = scans) */
    const Expr *match;  /* one fts5 source: the `t MATCH const` term ix came from */
    struct JoinTerms *terms; /* joins: the conditions one by one (joinplan.c; NULL: too many) */
    uint32_t by_paths, by_outer; /* … those that hold for rows the levels' lookups, the outer scan found */
    uint32_t by_lists;  /* … those tested on all rows of a level (LevelPath.mask) */
    uint32_t by_bounds; /* … those tested on the rows a level found (LevelPath.bounds) */
    uint64_t loose;     /* … levels where that did not tell for sure in the current round */
    struct EarlyTerms *early; /* … those tested before the last level has a row (joinearly.c; NULL: none) */
    uint32_t by_early;        /* … the bits of those that passed; */
    uint64_t early_at;        /* … the levels where early_pass has something to do; */
    bool early_first;         /* … early_row has: terms on the outermost table alone, tested before its row is copied */
    bool early_more;          /* … some may still become early (early_look) */
    bool hopeless;            /* … no row of a table passes: neither will the join (early_pass) */
    uint64_t unsure;    /* … levels whose lookup could not be used in the current round */
    const Expr *keyed; /* joins: the key filters of outer (keyfilter.c), as a scan of the outermost table alone reads them */
    const Expr *derived; /* joins: terms on constants that follow from the query's (access_derive) */
    const Expr *own;    /* … outer's WHERE */
    Table **past;       /* joins: … per level that is a function run again and again: a table that holds the rows it had */
    int lead;           /* joins with tables in the file: 1 + the source of which only the first lead_rows rows (of those that
                         * pass the conditions on it alone) are read, in the order of its column order_by (the last ones:
                         * last_rows); 0: none */
    int64_t lead_rows;
    uint64_t look_most; /* tables in the file: so many rows may be looked up by an index (0: as many as take less than all of them) */
    bool lead_all;      /* … and there were no more */
    bool lead_only;     /* … if that cannot be, read nothing (lead 0 then): the caller has another way */
    bool lead_more;     /* … fewer did not suffice: not if an index finds few rows of another table for its conditions */
    int led;            /* joins: 1 + the source, in memory, of which only the rows led_ix lead (0: none), set before */
    const uint32_t *led_ix; /* … scan_narrow: tables in the file are read for these only (lead.c) */
    size_t led_n;
    const struct Scan *led_was; /* … the join as SQLite has it, while this one is planned */
    struct Scan *outer; /* joins: the outermost table's rows, found as a scan of that table alone (access_plan_outer; NULL: paths) */
    struct SemiFilter *semi; /* joins: level-0 rows that may match (access_plan_semi) */
    const uint32_t *semi_ix; /* … listed from column copies: level 0 walks only these (NULL = all) */
    size_t semi_n;
    const struct NumTerm *cc_terms; /* one source: WHERE's leading numeric terms, tested on column copies block by block (colcache.h) */
    int cc_n;
    const struct LikeTerm *cc_likes; /* … and `column LIKE 'text'` terms behind them, tested on the texts of the rows left */
    int cc_nlike;
    const struct ColExpr *const *cc_exprs; /* … and comparisons of expressions over the copies (colexpr.h), of whole scans */
    struct ColCond **cc_conds;             /* … ready */
    int cc_nexpr;
    bool cc_all;        /* … they are all of WHERE */
    const Expr *cc_where; /* WHERE has terms that only copies of expressions' values could test: such are made when it is
                           * known that the scan reads its rows (scan_cc_now) */
    bool cc_on;         /* … in use: rows come from cc_buf */
    bool may_stop;      /* the caller may need only the first few rows that come (LIMIT without a sort): no copies made for them, */
    bool cc_later;      /* … these rows are tested by WHERE itself */
    bool found_soon;    /* … and they come soon if row after row is tested (near_found_soon) */
    bool cap_asked, cap_kept; /* the vector index was asked for the rows under WHERE's distance (scan_vec_first), and they are read */
    int enough;         /* after so many rows the caller will likely have what it wants: EXISTS (0: not known, or first_rows) */
    uint32_t *cc_buf;   /* positions of the current block that the terms do not reject */
    size_t cc_lo, cc_bn, cc_bi; /* next block's first position; rows in the buffer; next one */
    size_t cc_end, cc_step;     /* the scan's end (positions, or entries of ix); entries of the next block of ix */
    bool counts;        /* joins: the last level's rows are only counted (joincount.c): one comes for all that its lookup finds, … */
    size_t alike;       /* … standing for so many (1 when it is a row of its own) */
    bool can_count;     /* one table: a row may stand for several, too, */
    bool counted;       /* … and does (cold_stream_alike) */
    int first;          /* joins: 1 + the source that has to be the outermost (0: any; before scan_narrow) */
    bool sorts;         /* joins: the caller sorts the rows (join_sorted) if the loops get an order of their own by the
                         * tables' sizes (joinown.c), */
    int64_t sorts_most; /* … it wants so many of them (0: all), the first ones */
    const Expr *sorts_by; /* … by this column (NULL: another ORDER BY, or none); before scan_narrow */
    bool resorts;       /* … or scan_next does (joinsort.c); set with sorts */
    struct JoinSorted *sorted; /* … the rows it found */
    const Row **now;    /* … the current row of each source */
    const int *sqlite_ord; /* … and they have: the order SQLite's loops would have (as ord; NULL: the usual one) */
    const struct TableKey **sqlite_keys; /* … per level but the outermost the index they find rows by (NULL: the rowid or one column) */
    int *ord, *lvl;     /* joins in another loop order: ord[level] = source, lvl[source] = level (NULL = FROM order) */
    int *on_lvl;        /* … the level where item j's ON has all its tables */
    FillCols **cols;    /* … per source the columns the wide row takes (NULL: all; joinahead.c) */
    struct JoinAhead *ahead; /* … rows of the second level fetched ahead (NULL: none) */
    uint32_t steps;     /* … made so far, for Db.give_up */
    uint64_t empty;     /* … levels without rows in their current round (early_start) */
    uint64_t none_wanted; /* … LEFT JOINs of which WHERE wants no row that ON lets through (joinearly.c) */
    bool *fills;        /* joins: source k gives a row of NULLs where nothing matches (LEFT JOIN, FULL) */
    const struct Expr *sides; /* joins: SQLite goes through the outermost table by the sides of this OR (joinsides.c; NULL: another way) */
    const struct OrOrder **or_order; /* … and source k, one inside, by those of an OR, so (small tables; NULL: none) */
    const struct TableKey *walk; /* joins: SQLite walks the outermost table in the order of this index (NULL: no index), */
    bool walk_back;     /* … from its end (also through what an index finds) */
    const struct TableKey **by_key; /* joins: the index SQLite reads source k by, whose order the rows have (small tables; NULL: none; joincost.c) */
    uint32_t backs;     /* joins: the sources, but the outermost, that it reads from the end of that index, or of their rowids */
    const struct GroupOrder *groups; /* joins: the order of GROUP BY's groups if it is the loops' */
    bool by_rowids;     /* SQLite reads the (outermost) table by its rowids, and sorts */
    bool planned;       /* one source: the rows come in the order SQLite plans (covering.c) */
    bool **autos;       /* joins: the columns SQLite's automatic index on source k would look up (NULL: none) */
    /* one source without WHERE: only the first (last) so many rows in rowid
     * order are looked at (-1 = not known); set before scan_narrow */
    int64_t first_rows;
    int64_t skip_rows;  /* … of which the caller skips the first ones (OFFSET, no WHERE but for bounds on the rowid); */
    int64_t skipped;    /* … so many of those were not read and will not come (after scan_narrow) */
    bool last_rows;
    int order_by;       /* … in the order of this column (-1: rowid order; ties by rowid), */
    const Expr *order_e; /* … (ORDER_ITEM) of this expression, which an index has as an item, */
    int order_coll;     /* … under this collation */
    bool order_nulls;   /* … NULLs do not count (min of the column) */
    bool order_ties;    /* … then by the rowid, in the same direction: of equal rows, too, only the first are wanted */
    bool order_rowid;   /* ORDER BY the rowid it is, also with a WHERE */
    bool end_rows;      /* … only the first and the last row are (min and max of the rowid) */
    const Expr *topk_e; /* … ORDER BY topk_e ascending LIMIT topk_k (all rows else) */
    int64_t topk_k;
    bool topk_last;     /* … NULLS LAST */
    struct NearPairs *pairs; /* joins: ORDER BY a distance between two tables' vectors LIMIT k (vecnear.c; NULL: not) */
    bool topk_exact;    /* … and not approximately, whatever the recall target: only ORDER BY the distance itself
                           with a LIMIT may be answered so (SPEC stage 3) */
    bool topk_within;   /* cold_near: all rows with topk_e < topk_below, if they are fewer than topk_k */
    double topk_below;
    int64_t topk_first; /* … unless reading row after row soon finds so many (0: no such number) */
    bool topk_only;     /* … of a table in the file by its index there, or not at all: then its stand-in is */
    bool topk_none;     /* … empty, and this is set */
    bool topk_nones;    /* scan_vec_topk: rows without a distance are among those left */
    size_t rows_read;   /* … rows a search in the file looked at (vindex_cold_topk) */
    int star_src;       /* 1 + the source of a join that is not read whole from the file: the others become lookups
                         * for its rows then (starfile.c; 0: none), */
    bool star_left;     /* … cold_fill_join left it so */
    bool any_order;     /* the order of the rows does not show in the result; a stream from an index
                         * (cold_cover.h) then comes as that has them: */
    int run_cols[2];    /* … sorted by these columns, */
    int nrun;           /* … so many (0: not known to be) */
    bool can_cover;     /* only the columns that ctx->sel names are read of the tables' rows */
    bool can_stream;    /* … a row and its values are not used after the next scan_next (only
                         * values computed from them: cold.c) */
    bool failed;        /* ctx->err is set: a table could not be read */
    /* joins whose last item is a RIGHT or FULL JOIN: rowids of its rows
     * that matched; after the loops, the others with NULLs before them */
    bool rj;
    bool dropped;       /* access_drop_fills was here: it goes over the joins once, as SQLite */
    struct RowidSet *rj_hit;
    bool rj_phase;
    const uint32_t *rj_ix; /* … the rows in the order SQLite reads them then (small tables; NULL: by rowid) */
    size_t rj_pos;
    bool started, done;
    bool level_failed; /* a lateral table function failed (ctx->err set) */
} Scan;

void scan_init(Scan *sc, const SourceList *sl, const FromItem *items, EvalCtx *ctx);
/* Instead of all of scan_next: the column e of the rows a scan has listed by
 * their positions, x IN (SELECT id FROM t WHERE k = 5), copied to the sink in
 * one loop. False: not so. */
bool scan_column(const Scan *sc, const Expr *e, struct RowSink *sink);
/* Returns false at the end, or on error with *ok = false. */
bool scan_next(Scan *sc, bool *ok);
/* One table and WHERE … rowid (or INTEGER PRIMARY KEY) = integer constant
 * [AND …]: limits the scan to that row by binary search when the rows are
 * in rowid order. Else WHERE … indexed_column = constant [AND …]: limits
 * it to the rows a column index (colindex.h) finds. WHERE is still applied
 * to every row. */
void scan_narrow(Scan *sc, const Expr *where);
/* Goes past the next n rows of a scan that yields only rows WHERE keeps
 * (none, or Scan.exact), before its first scan_next: how many it could
 * (OFFSET; 0 for joins and tables whose rows come in on demand). */
int64_t scan_skip(Scan *sc, int64_t n);
/* The rows a narrowed one-table scan found, in the order of index k. */
void scan_by_key(Scan *sc, const TableKey *k);
/* The rows found by an index in the order of the table. */
void scan_by_rowid(Scan *sc);
/* keyorder.c: … and n row positions of t. */
void rows_by_key(const Table *t, const TableKey *k, uint32_t *pos, size_t n);
bool rows_in_key_order(const Table *t, const TableKey *k, const uint32_t *pos, size_t n);
/* Every row's position in the order of index k (equal keys by rowid). */
const uint32_t *key_order(Arena *a, const Table *t, const TableKey *k);
/* The n rows an UPDATE of a small table changes, in the order SQLite finds
 * them in: what OR IGNORE keeps depends on it. *key: the columns of the
 * index it does so by (not: NULL). */
void change_order(EvalCtx *ctx, const SourceList *sl, const Expr *where, size_t *pos, size_t n, const int **key, int *nkey);
/* A join whose rows come by the rowid of its outermost table: is e that
 * rowid? desc: the outermost table is walked backwards from now on. Also
 * an indexed column of that table, when the first keep rows are wanted (0:
 * not known) and are likely to be found soon (scan_walk_for, covering.c). */
bool scan_join_by(Scan *sc, const Expr *e, bool desc, int64_t keep);
bool scan_walk_for(Scan *sc, int k, const Expr *e, bool desc, int64_t keep);
/* The results of subqueries kept by key (subgroups.c) go, at the end of the
 * statement. */
void sub_groups_free(Db *db);
/* narrow.c: the rowids WHERE's AND terms on a constant allow (t: the one
 * source): bounds (lo > hi: none), or a sorted list from an IN (of a
 * subquery: only with subs); false if there is no such term. */
bool scan_rowid_bounds(Scan *sc, Table *t, const Expr *where, int64_t *lo, int64_t *hi);
/* Is WHERE no more than such bounds, integers? (Then the first rows are found by their places.) */
bool scan_rowids_alone(const Table *t, const Expr *where);
bool scan_rowid_list(Scan *sc, Table *t, const Expr *where, bool subs, const int64_t **ids, int *n);
/* `rank MATCH 'bm25(10.0, 5.0)'` (or = …) in WHERE, before it is bound: what
 * the column rank of that fts5 table is in this query (FromItem.rank_w); the
 * term goes. fts_rank_set: the same for t('query', 'bm25(…)'). False: no such
 * function. */
bool fts_rank_terms(EvalCtx *ctx, Select *s, SourceList *sl, Expr **where);
bool fts_rank_set(EvalCtx *ctx, FromItem *it, Source *s, const Expr *text);
/* Does e read no row of this query (constants, enclosing queries' columns,
 * subqueries that depend on no more; sl NULL: no subqueries), and give one
 * value while it runs? */
bool reads_no_row(const SourceList *sl, const Expr *e);
/* The bound condition *w without what is fixed in it, (5 IS NULL OR a = 5) is
 * a = 5; NULL: it is true (wherefix.c). False: ctx->err is set. */
bool where_fix(EvalCtx *ctx, Expr **w);
/* starjoin.c: what an EX_LOOKUP reads: column col (the number of columns: the
 * rowid) of table t's row that has Expr.a's value in column by (-1: as its
 * rowid), NULL if there is none. */
typedef struct DimRef {
    Table *t;
    uint64_t birth, version; /* … as it was: Table's */
    int col, by;
    const struct HitScores *hits; /* not NULL: no column but the rank of the row with this rowid in a keyword search (ftshits.h) */
    const Expr *of; Value *room;  /* … or an expression on that row, which is copied to room */
} DimRef;
bool dim_same(const DimRef *x, const DimRef *y);
/* norows.c: does s give no rows, whatever is in its FROM, for its WHERE
 * (1 = 0)? Is it LIMIT 0? */
bool no_rows(Db *db, Select *s);
bool limit_none(const Select *s);
/* A `t MATCH constant` term of the AND chain w; NULL: none. runs: the query
 * may be another one each time this (sub)query runs (reads_no_row). */
const Expr *fts_match_term(const Expr *w, const Table *t, bool runs);
/* One table: a MATCH (*own) with other conditions, which leave most of its
 * rowids: its best rows are worth testing first. */
bool scan_rank_late(Scan *sc, const Expr *where, const Expr **own);
/* A join level (fts_narrow.c, access.c LP_MATCH) whose rows match a text of
 * the levels before it: … FROM topics q JOIN docs_fts f ON f MATCH q.text.
 * Its term; when it starts anew, the positions (ascending) of the rows that
 * can match, valid until the next call (*exact: that all do). False: not
 * known. */
struct MatchLevel *match_level_find(Scan *sc, int k, const Expr *where);
const Expr *match_level_term(const struct MatchLevel *ml);
bool match_level_rows(Scan *sc, int k, struct MatchLevel *ml, const uint32_t **list, size_t *n, bool *exact);
/* Is e the rank (rank, bm25(t), bm25(t, constants)) of the MATCH fc? plain:
 * without weights. */
bool fts_by_rank(const Expr *e, const struct FtsMatchCache *fc, bool plain);
/* Joins: row r (NULL: all NULLs) of source k into the wide row. */
void scan_fill(Scan *sc, int k, const Row *r);
/* access.c: which column of source k a join's expression is (ncols: the
 * rowid; -1: none of it), and the source a wide-row column belongs to. */
int access_level_col(const SourceList *sl, int k, const Expr *e);
int access_src_of_col(const SourceList *sl, int col);
/* scan_cc.c: rows by their column copies, block by block (Scan.cc_*): a
 * scan starts so if scan_narrow prepared it; the next row position, or
 * SIZE_MAX at the end. */
void scan_cc_prepare(Scan *sc, const Table *t, const Expr *where);
void scan_cc_start(Scan *sc, Table *t);
/* The scan is about to test all its rows: the copies of values that are worth it (computed.h) join its terms. */
void scan_cc_now(Scan *sc, const Table *t);
size_t scan_cc_next(Scan *sc, Table *t);
/* Does it test anything there? */
static inline bool scan_cc_any(const Scan *sc) { return sc->cc_n || sc->cc_nlike || sc->cc_nexpr; }
/* All rows of t that WHERE lets through, by the copies alone but for a few
 * values: ascending. False: not worth it, or not to be said. */
bool scan_cc_list(Scan *sc, Table *t, Expr *where, uint32_t **pos, size_t *m);
/* fts_narrow.c: `t MATCH constant` in WHERE: only rows the posting index finds. */
bool scan_narrow_match(Scan *sc, Table *t, const Expr *where);
/* After scan_narrow, for SELECT … FROM t WHERE t MATCH const ORDER BY
 * rank [, …] LIMIT k (no other WHERE terms, no DISTINCT; rank or bm25(t)
 * also with constant weights, also through a result alias): the scan visits only the
 * rows whose rank can be among the first k (fts_match_topk). False on an
 * error (ctx->err set). */
bool scan_rank_topk(Scan *sc, const Select *s, const ResultCol *rcs, const int *ref, int64_t k);
/* After scan_narrow, for SELECT … FROM t [WHERE …] ORDER BY
 * vec_distance_cosine|l2(col, constant) [, …] LIMIT k (one table, no
 * DISTINCT): the scan visits only the rows whose distance can be among the
 * first k (vecscan.c). Leaves the scan alone when it can't tell. */
bool scan_vec_topk(Scan *sc, const Select *s, const ResultCol *rcs, const int *ref, int64_t k);
/* score.c: an expression that only ever rises or only ever falls with one
 * distance or rank in it, whatever the constants: 1 - d, 100 * (1 - d / 2),
 * 1 / (1 + d), round(d, 4), and min() or max() of one. Rounding makes some
 * values equal, but never turns two round. */
enum { SCORE_STEPS = 6 };
typedef struct ScoreStep {
    OpKind op;  /* OP_NONE: round(x, k) */
    bool left;  /* the constant k is the left operand */
    double k;
} ScoreStep;
typedef struct Score {
    const Expr *in;  /* the distance or rank */
    const Expr *agg; /* the min() or max() on the way to it, or NULL */
    bool down;       /* falls as it grows */
    int n;
    ScoreStep step[SCORE_STEPS]; /* from the inside out */
} Score;
/* Is there a distance between vectors in e (bound or not)? */
bool expr_names_distance(const Expr *e);
bool score_of(EvalCtx *ctx, const Expr *e, Score *s);
bool score_steps_same(const Score *a, const Score *b);
/* `score op c`: *below such that no distance above it passes. */
bool score_below(const Score *s, OpKind op, double c, double *below);
/* e with the argument of its min() or max() in the place of that. */
const Expr *score_per_row(Arena *a, const Expr *e, const Expr *agg);
/* jointopk.c: ORDER BY a distance or a rank, or a score made of one, LIMIT
 * k over a join (or over one table: scores, and min(distance) by groups).
 * _plan (before scan_narrow): is e, ordered as `by` says, one of a single
 * source? _round, in place of scan_narrow: a scan of only that table's best
 * `take` rows and what they join (*all: there are no more); false: not
 * possible, use a scan of its own. */
typedef struct JoinTopk {
    int src;
    const Expr *e;     /* the distance or rank … */
    OrderTerm order;   /* … and which of it come first */
    const Expr *score; /* what is made of it (NULL: nothing), ordered by `by` */
    OrderTerm by;
    size_t take, rows; /* rows: the table's */
    size_t fit;        /* … in the first round, if the search tests the conditions on the other tables, too (0: not known) */
    size_t needed;     /* so many are likely to be enough (_first; 0: not known) */
    double join_ns;    /* what the join takes without them (_first; 0: not known) */
    double among;      /* so many rows the table's own conditions let through (known if join_ns is) */
    bool nones;        /* a round took rows without a distance, too */
    bool late;         /* one table: the best of all rows that satisfy own (NULL: of all), WHERE to be tested on them */
    const Expr *own;
    bool exact;        /* Scan.topk_exact */
    const uint32_t *given; /* a round of these rows, not of the best ones (NULL) */
    size_t ngiven;
} JoinTopk;
bool join_topk_plan(JoinTopk *j, Scan *sc, const Expr *e, const OrderTerm *by, int64_t most);
/* After a round with rows that have no distance (nones), for s with GROUP BY:
 * all rows of the groups of these. False: they are many, or not to be had soon. */
bool join_topk_mates(const JoinTopk *j, const Scan *sc, const struct Select *s, uint32_t **rows, size_t *n);
/* Is it faster to find the rows that the conditions on the other tables
 * leave, by the join as any other, than to join the nearest (best) ones? */
bool join_topk_first(JoinTopk *j, struct Select *s, const SourceList *sl, EvalCtx *ctx, int64_t most);
/* got of `most` rows came of the last round's: how many to take in the next. False: too many. */
bool join_topk_next(JoinTopk *j, struct Select *s, int64_t most, size_t got);
/* What a run learnt: were the nearest rows of any help (not: it took all, or the join is faster)? */
void join_topk_told(struct Select *s, bool help);
double join_topk_ns(const JoinTopk *j); /* about what the rounds, or the join, take */
bool join_topk_skip(struct Select *s); /* … then this run does without */
bool same_score(const Scan *sc, const Expr *x, const Expr *y); /* … the same one, of the same source */
bool join_topk_round(JoinTopk *j, Scan *sc, const Select *s, bool *all);
/* o, a scan of one table not narrowed yet: only its rows that satisfy own
 * and are among the best j->take, ties included (*all: every such row).
 * False: not possible, or o->failed. */
bool join_topk_best(JoinTopk *j, Scan *o, const Expr *own, bool *all);
/* One table: an index would find m rows for WHERE, but by the lists of a vector
 * index, by clusters, or by a pass over the column copies of WHERE and the
 * vectors the rows that are near enough, or the nearest (Scan.topk_e), are found sooner. */
bool scan_vec_wide(Scan *sc, const Expr *where, const uint32_t *pos, size_t from, size_t m, bool list);
/* One table, ORDER BY the distance e: with no index, and a WHERE that takes
 * longer to test than a distance to compute and that many rows pass (*share),
 * the nearest rows are worth testing first (JoinTopk.late, own). */
bool scan_vec_late(Scan *sc, const Expr *where, const Expr *e, const Expr **own, double *share);
/* A term `vec_distance_*(column, constant) < number` of WHERE: the scan
 * visits only the rows it can keep (their distances, or bounds, computed
 * in one loop), unless scan_vec_topk serves an ORDER BY such a distance. */
void scan_vec_below(Scan *sc, const Expr *where);
/* … by a vector index or clusters, if they are fewer than the rows a list of
 * so many values has. */
bool scan_vec_first(Scan *sc, const Expr *where, size_t listed);
/* The scan visits the rows with the least distance e, ties included: does
 * where put a number on e that one of them is above? Then no other row
 * passes. */
bool scan_past_cap(Scan *sc, const Expr *where, const Expr *e);
/* After scan_vec_topk, for SELECT … FROM t [WHERE numeric column terms]
 * ORDER BY col [, …] LIMIT k with col a numeric column no index leads
 * (aggscan.c): from col's copy, the scan visits only the rows whose col
 * is at least as good as the k-th best (ties all in, in scan order), so
 * the collector picks the same rows as from a full scan. Leaves the scan
 * alone when it can't tell. */
bool scan_col_topk(Scan *sc, const Select *s, const ResultCol *rcs, const int *ref, int64_t k);
/* topkeys.c: of a large table only the rows that can be among the first k in
 * the order of e, what the (first) ORDER BY term by sorts: */
typedef enum TopWant {
    TOP_VALUES, /* with one of its k best values (or a NULL that comes before them), for the first k groups or different rows; */
    TOP_EQUALS, /* the k best rows and those equal to the last of them, as other terms follow; */
    TOP_ROWS,   /* the k best rows alone */
} TopWant;
/* False, the scan as it was: it cannot tell, or not many rows would stay out. */
bool scan_top_keys(Scan *sc, Expr *where, const Expr *e, const OrderTerm *by, int64_t k, TopWant want);
/* aggscan.c: one group (no GROUP BY) over one table whose rows all pass
 * WHERE as scanned (no WHERE, or an exact index or rowid slice), before
 * the first scan_next: count/sum/total/avg/min/max of plain columns read
 * the filter_scan column copies (colcache.h, colcache_view_cheap) by row
 * position instead of the rows, in the scan's order, into states (nagg
 * of them, zeroed). Returns false when it does not apply (nothing done);
 * else the scan is done, *ok is false on an error, and *any tells whether
 * a row was read, *rowpos then the row the bare columns take (the first,
 * or where aggregate bare_agg last took a new value). */
bool agg_scan_copies(Scan *sc, const Select *s, Expr *const *calls, const AggKind *kinds, int nagg, int bare_agg,
                     AggState *states, size_t *rowpos, bool *any, bool *ok);
/* GROUP BY up to four columns (or col % c, col / c, c > 0, or what colexpr.h
 * computes) read from column copies, the aggregates as agg_scan_copies: false
 * when that does not apply (nothing read); else the scan is done, *ok is false
 * on an error, and *out lists the groups in order of their first row. */
typedef struct GroupOut {
    size_t n;
    Value *keys;      /* per group the GROUP BY terms' values (arena a) */
    AggState *states; /* … nagg states (arena a) */
    size_t *row;      /* … the row that bare columns are read from (malloc'd, the caller's) */
} GroupOut;
bool group_scan_copies(Scan *sc, const Select *s, Expr *const *calls, const AggKind *kinds, int nagg, int bare_agg,
                       Arena *a, GroupOut *out, bool *ok);
/* SELECT DISTINCT over one table, before the first scan_next: if copies tell
 * the results apart, the scan reads only the first row with each (true). */
bool scan_different(Scan *sc, const Select *s, const ResultCol *rcs, int ncols);
/* joincount.c, after scan_narrow: of the last level of the join s reads,
 * nothing is wanted but how many rows there are (Scan.counts, alike). */
bool scan_counts(Scan *sc, const Select *s, const ResultCol *rcs, int ncols, const int *ref, Expr *const *calls, const AggKind *kinds, int nagg);
/* Joins (access.c): plans each level's access path from ON and WHERE
 * (sets sc->paths, or leaves it NULL when every level scans); starts a
 * level's round (its keys read the earlier levels' current rows); next
 * row of the round, NULL at its end. */
void access_plan_join(Scan *sc, const Expr *where);
/* A value for level k (NULL e: yes) that is fixed while the level runs: a
 * constant, an outer query's column, a column of an earlier level, or an
 * expression of those (b.k = a.k + 1) without subqueries, aggregates or
 * windows. lvl: loop level of each source (NULL: FROM order). */
bool access_key_ok(const SourceList *sl, const int *lvl, int k, const Expr *e);
bool access_conv_col(int col_aff, const Expr *key);
bool access_is_equal(const Expr *w);
int access_expr_aff(const Expr *e); /* its affinity in comparisons (-1: none) */
int access_level_col(const SourceList *sl, int k, const Expr *e); /* the column of source k it is (ncols: the rowid), else -1 */
/* joincost.c, before access_plan_join: which LEFT JOINs may give rows of
 * NULLs (Scan.fills), the order of the loops (Scan.ord, lvl, on_lvl), as
 * SQLite's planner without statistics picks it, and the tables it would
 * read through an automatic index (Scan.autos). */
void access_plan_order(Scan *sc, const Expr *where);
/* The one table of a subquery that SQLite makes for it (a view's rows, …)
 * may get an automatic index there too, by which equal keys come: a small
 * one is put in that order (once). False on an error. */
bool access_in_line(EvalCtx *ctx, struct Select *s, SourceList *sl);
bool item_same_again(Db *db, const FromItem *it, const Table *t, const EvalCtx *ctx); /* sources.c */
Table *table_in_line(EvalCtx *ctx, const Source *src, const bool *keys); /* (NULL: it is) */
/* Table.expected for the result of s, whose FROM is sl (all bound;
 * grouped: it has aggregates or GROUP BY). For compounds: of a UNION [ALL]
 * of two results; at most that many rows. */
short access_expected(EvalCtx *ctx, const SourceList *sl, const Select *s, bool grouped);
short expected_sum(short a, short b);
short expected_limit(short e, const Expr *limit);
short expected_rows(uint64_t n);
/* joinown.c: whether the result is the same in whatever order the rows of
 * the join come (aggregates, all bound); then, if another order of the
 * loops than ord (level by level the sources) is thought to be much
 * faster by the tables' real sizes, puts it there. */
bool own_order_free(const Scan *sc);
/* The share of source s's rows that its own conditions let through, and how
 * many rows of t have the same value in column c: judged by samples. */
double own_share(Scan *sc, int s);
double own_passing(const Scan *sc, const Table *t, const Expr *own); /* the share of t's rows that pass own (NULL: all), tried on some */
double own_per_key(const Table *t, int c, Arena *a);
bool own_order(Scan *sc, int *ord); /* (also with Scan.sorts) */
/* About how many rows `t MATCH constant` w finds, at most, by its words' postings (all, if there is no index). */
double fts_rows_about(EvalCtx *ctx, const Expr *w);
/* What s's join costs in the best order of its loops, in ns, and how many
 * rows it gives; INFINITY: not known (*own stays as it is). *own: how many rows
 * source src's own conditions let through, or its MATCH finds. */
double own_least(EvalCtx *ctx, const struct Select *s, const SourceList *sl, int src, double *rows, double *own);
/* joinsort.c: scan_next where the loops have an order of their own that must
 * not show (Scan.resorts): all rows that step gives, sorted as SQLite's
 * loops would find them. */
typedef bool (*ScanStep)(Scan *sc, bool *ok);
bool join_resorted(Scan *sc, ScanStep step, bool *ok);
bool looks_alike(const Expr *e); /* values of e that are equal look alike: no 1 and 1.0, no 'a' and 'A' */
/* The order SQLite reads the rows of a one-table query in: rowids, or an
 * index's keys (backwards: back), by which it finds them, or which gives
 * ORDER BY's order or holds all it reads (covering.c follows it). */
typedef struct GroupOrder { /* the order of groups without ORDER BY that come from sorted rows: */
    int *term;  /* by which of the GROUP BY terms first, … */
    bool *desc; /* … greatest first */
    int n;
    bool odd;   /* not simply by all terms, ascending */
} GroupOrder;
typedef struct RowOrder {
    enum { ROWS_AS_THEY_ARE, ROWS_BY_ROWID, ROWS_BY_INDEX, ROWS_BY_SIDES } how; /* (the first: not known) */
    const struct TableKey *key;
    bool back;
    bool finds;  /* the key finds rows for WHERE (else it is walked) */
    bool covers; /* … walked, and holds all that is read */
    bool asked;  /* … and gives all of ORDER BY; */
    bool sorted; /* … as our rows come, too (not with the NULLs at the other end) */
    const GroupOrder *groups; /* GROUP BY: rows come sorted by it (NULL: SQLite sorts them) */
    const Expr *sides; /* ROWS_BY_SIDES: the OR (joinsides.c) */
} RowOrder;
RowOrder access_row_order(Scan *sc, const Expr *where);
enum { ORDER_ITEM = 1 << 28 }; /* (Scan.order_by: Scan.order_e) */
/* ixterms.c: is e an item of an index of the one table t? */
bool ix_has_item(const EvalCtx *ctx, Table *t, const Expr *e);
/* ixterms.c: does WHERE let only rows through for which the condition of a partial index of t holds? */
bool ix_holds(Arena *a, const Expr *where, const Table *t, const Expr *condition);
/* Is condition w true in no row where x is NULL? */
bool ix_needs(Arena *a, const Expr *w, const Expr *x);
/* joinor.c: the sides of w, an OR, a list too with an equality for each of its
 * values; how many (more than max: too many). */
int or_sides_of(Arena *a, const Expr *w, const Expr **at, int n, int max);
/* joinsides.c: … the rows of sc, a scan of one table, side by side of that OR,
 * which pass rest, too (NULL: nothing). False: a condition fails. */
bool scan_by_sides(Scan *sc, const struct Select *s, const Expr *sides, const Expr *rest);
/* WHERE without that OR (NULL: nothing else). */
const Expr *where_without(Arena *a, const Expr *where, const Expr *sides);
/* The sides of an OR that finds a join level's rows, as SQLite goes through
 * them, and the index in whose order it reads those of each (NULL: rowid). */
typedef struct OrOrder {
    const Expr *sides;
    int n;
    struct {
        const Expr *w;
        const struct TableKey *key;
    } at[];
} OrOrder;
/* … for the outermost table k of a join (Scan.sides). */
void join_by_sides(Scan *sc, int k, const struct Select *s);
/* joinplan.c: may the loops run in any order (no RIGHT or FULL JOIN, no
 * item that reads those before it)? */
bool access_reorders(const Scan *sc);
/* Condition j (0: WHERE, else item j's ON) if level k's rows may be found
 * by it: not WHERE for a LEFT JOIN's table, no other item's LEFT JOIN. */
const Expr *access_cond(const Scan *sc, const Expr *where, int k, int j);
/* The sources whose columns e names, a bit each (with a subquery in it: all). */
uint32_t access_reads(const SourceList *sl, const Expr *e);
/* … those that a subquery reads (it has been bound; not known: all). */
uint32_t access_sub_reads(const SourceList *sl, const struct Select *q);
/* The conditions (bits, 0: none) that hold for exactly the rows level k's
 * index lookup finds; whether no others name source k; the rows left of its
 * current round, which ends (1: they have to be tested). */
uint32_t access_exact_terms(const Scan *sc, int k);
/* e, which reads source s alone, as a scan of that table by itself numbers
 * its columns; all conditions on source k alone, so. */
Expr *access_rebased(Arena *a, const Expr *e, const Source *s);
const Expr *access_own_terms(const Scan *sc, int k);
/* w reads source k alone, if by a look into what a subquery gives (it is bound). */
bool access_alone_term(const SourceList *sl, int k, const Expr *w);
const Expr *access_own_plain(const Scan *sc, int k); /* … but those with a subquery */
bool access_only_terms(const Scan *sc, int k, uint32_t bits);
size_t access_level_rest(Scan *sc, int k);
/* Does e read no table but source k? */
bool access_local_to(const SourceList *sl, int k, const Expr *e);
/* joinplan.c: the AND terms of WHERE and the ONs (Scan.terms), and the bit
 * of one. A term that holds for the current rows because of how they were
 * found is not evaluated again: all of WHERE's (Scan.exact is set by row),
 * those of an item's ON (1 it passes, 0 not, -1 an error). */
void access_terms(Scan *sc, const Expr *where);
/* … clears Scan.fills of the LEFT JOINs whose rows of NULLs a condition drops. */
void access_drop_fills(Scan *sc, const Expr *where);
/* … Scan.rj of a RIGHT or FULL JOIN whose unmatched rows WHERE drops. */
void access_drop_right(Scan *sc, const Expr *where);
uint32_t access_term_bit(const Scan *sc, const Expr *w);
/* Does testing the condition of that bit make texts or other values that take memory (and nothing that stays)? A join may
 * test it a billion times: so in an arena of its own, which is emptied right after. */
bool access_term_makes(const Scan *sc, uint32_t bit);
typedef struct TermArena {
    ArenaMark mark;
    Arena *arena, *keep;
} TermArena;
static inline TermArena term_arena_begin(EvalCtx *ctx) {
    Arena *own = &((Db *)ctx->db)->term_arena;
    const TermArena was = {arena_mark(own), ctx->arena, ctx->keep};
    eval_borrow(ctx, own);
    return was;
}
static inline void term_arena_end(EvalCtx *ctx, TermArena was) {
    ctx->arena = was.arena;
    ctx->keep = was.keep;
    arena_release(&((Db *)ctx->db)->term_arena, was.mark);
}
bool access_where_holds(const Scan *sc);
/* Does the row found pass WHERE (*keep)? False: an error in it. Of a join
 * only the terms that do not hold already are tested. */
bool scan_where_ok(const Scan *sc, EvalCtx *ctx, Expr *where, bool *keep);
bool where_ok(EvalCtx *ctx, Expr *where, bool *keep);
bool access_term(const Scan *sc, int i, const Expr **w, int *from); /* term i; from: 0 WHERE, else an item's ON; false: no more */
uint32_t access_held_found(const Scan *sc); /* the bits of those that hold by the way the rows were found */
/* joinearly.c: terms tested before the last level has a row. After the
 * other access_plan_… functions; do the terms due once level L has a row
 * pass; can the LEFT JOIN's level k have rows; after a row of the last
 * level: is testing the terms with subqueries early worth it (false: an
 * error). early_own: the terms on level k alone (their bits), early_list:
 * the rows of t that pass them (in the order given, NULL: the table's);
 * NULL if one gives an error. */
void early_plan(Scan *sc);
/* joinahead.c: as the loops start, then after each row of the outermost
 * table (sc->ahead set). False: an error. */
bool ahead_plan(Scan *sc);
void ahead_fetch(Scan *sc);
/* The key by which level k finds its rows by rowid, or NULL. */
const Expr *access_rowid_key(const Scan *sc, int k);
bool early_row(Scan *sc, const Row *r);
bool early_pass(Scan *sc, int L, const Row *r); /* (r: the level's row, NULL: none) */
bool early_where(Scan *sc, int L, const Row *r); /* … WHERE's terms before the ON of level L, if that can be an error */
bool early_start(Scan *sc, int k);
bool early_look(Scan *sc);
/* A row of level L is tested on the ONs there: the same for their terms. */
bool early_tests(Scan *sc, int L);
/* The only source that w reads, a condition with a subquery that runs for each of its rows (and has been bound); else -1. */
int early_sub_source(const Scan *sc, const Expr *w);
uint32_t early_own(const Scan *sc, int k);
/* Is e made of columns, constants, operators and functions that always give
 * the same for the same arguments, without subqueries? */
bool early_plain(const Expr *e);
bool early_may_fail(const Expr *e, const Table *t); /* … can it be an error for some row (of t alone, if not NULL)? */
const uint32_t *early_list(Scan *sc, int k, uint32_t terms, const uint32_t *order, size_t *n);
int access_on_passes(Scan *sc, int item);
/* … for joins that are all inner: a.x = b.y and b.y < 5 give a.x < 5 (Scan.derived). */
void access_derive(Scan *sc, const Expr *written);
/* joinplan.c: the rows of sc's loops in the order that the plan `was` has them in. */
void access_order_as(Scan *sc, const Scan *was);
/* joinplan.c, after access_plan_join: the terms on the outermost table alone
 * may find its rows as in a query of one table (rowids, indexes, column
 * copies): Scan.outer. */
void access_plan_outer(Scan *sc);
/* keyfilter.c: terms `key IN (…)` for a scan of source s alone, the outermost
 * table of which own leaves many rows: the keys of the inner tables' rows that
 * pass their own conditions, where they are few. NULL: none. */
Expr *key_filters(Scan *sc, int s, const Expr *own);
Scan *access_alone(Scan *sc, int k);
/* coldsets.c: own, the conditions on source k alone, whose table is still in
 * the file, with what those on its partners say of it: key IN (SELECT …);
 * *all: that is all of them. */
const Expr *cold_partner_sets(Scan *sc, int k, const Expr *own, bool *all);
/* All conditions on source k alone, for a query of its table alone (NULL:
 * none, or with subqueries), and that query, whose results are to be set. */
Expr *select_alone_terms(Scan *sc, int k);
struct Select *select_alone(Arena *a, const FromItem *item, Expr *own);
/* Whether join level k has no lookup path (it scans its table). */
bool access_level_scans(const Scan *sc, int k);
/* Do the rows of level k's source k, not the outermost, come by ascending rowids for each row of the loops around? */
bool access_level_by_rowid(const Scan *sc, int k);
/* One table, not narrowed: visit the rows in the order of the index on
 * col (for ORDER BY col … LIMIT). False if no index is usable. */
bool scan_index_order(Scan *sc, int col);
/* ixpick.c: the scan takes an index that gives its rows in the order of
 * by (columns, or expressions some index has), where conditions of WHERE fix all columns before them,
 * and that finds no more than about twice the rows it reads now. now:
 * build the index if it is not. */
bool scan_order_index(Scan *sc, const Expr *where, const Expr *const *by, int n, bool now);
/* Whether a one-table scan yields rows in ascending order of these
 * columns (rowid = -1) as far as they go. */
/* covering.c: small tables are scanned in the order of an index where
 * SQLite does (one that holds every column the query reads; in joins also
 * one walked for ORDER BY or GROUP BY). */
struct Select;
void scan_covering(Scan *sc, const struct Select *s);
/* Before the first scan_next of a join whose rows may come in any order: all
 * rows of a large outermost table in the order of the column that the next
 * table is looked up by with several columns, if an index has that: what one
 * lookup reads, the next one mostly reads, too. */
void join_walk_by_key(Scan *sc);
/* After scan_sorted_by: yield the rows in the opposite order; descend by the
 * columns cols (n): equal keys of an index of our own stay in the order of
 * the scan, as SQLite, which has no such index, sorts them. */
void scan_reverse(Scan *sc);
void scan_descend(Scan *sc, const int *cols, int n);
/* ixpick.c: the rows of an index with DESC items, which the scan is in the
 * order of (ascending), for ORDER BY its first n that vary, all `desc` or none: as
 * SQLite walks it, so ties come as there. False: it has none, or is large. */
bool scan_desc_walk(Scan *sc, int n, bool desc);
bool scan_sorted_by(Scan *sc, const int *cols, int n);
void access_level_start(Scan *sc, int k);
/* … it has no row now and will never have one (a constant key that is not
 * there, or its own conditions pass none), and the join needs one. */
bool access_level_void(const Scan *sc, int k);
const Row *access_level_next(Scan *sc, int k);
/* Joins (semijoin.c): a WHERE AND-term `a.x IS NOT NULL OR b.y IS NOT NULL OR …` over
 * levels whose ON has `level_col = level0_col` lets a level-0 row through
 * only if one of those levels holds its key (hash sets of their values,
 * built once per scan; exact only for numeric keys, else not used): the
 * other level-0 rows can't satisfy WHERE. Sets sc->semi or leaves it NULL. */
void access_plan_semi(Scan *sc, const Expr *where);
/* Whether level-0 row r may produce rows (sc->semi set). */
bool access_semi_pass(const struct SemiFilter *f, const Row *r);
/* EXPLAIN QUERY PLAN: one line per join level, outermost first. */
void access_plan_note(Scan *sc);

/* ---- select.c, collect.c ---- */
/* The value of a LIMIT or OFFSET expression: an integer, a real without
 * a fraction or text reading as one, else "datatype mismatch". */
bool eval_limit(EvalCtx *ctx, Expr *e, int64_t *out);

/* A result row and its ORDER BY keys. */
typedef struct SortRow {
    Value *vals;
    Value *keys;
} SortRow;

/* Stable sort by keys (NULLS FIRST/LAST, DESC as in terms). */
void sort_rows(SortRow *rows, size_t n, const OrderTerm *terms, int nterms);
/* Serializes a row so that rows equal for DISTINCT give equal bytes. */
void distinct_key(StrBuf *sb, const Value *vals, int n);

/* Receives the result of a SELECT: begin once (column count and names),
 * then row per result row. vals are valid until the statement ends (they
 * live in the statement arena or in table rows). Returning false stops the
 * query; the callback must have set err. */
struct RowSink {
    bool (*begin)(RowSink *k, int ncols, const char *const *names);
    bool (*row)(RowSink *k, const Value *vals);
    /* one column: room for the next n rows' values, which the caller fills (NULL: only row() takes them) */
    Value *(*room)(RowSink *k, size_t n);
    void *ud;
    DbError *err;
    bool one;   /* a scalar subquery: its first row is all that is read */
    bool few;   /* … or EXISTS: the first row that comes ends the query, */
    bool ends;  /* … also where it runs for each row of another one */
    bool typed; /* the columns' affinities and collations matter (a temporary table): scalar subqueries among them are bound first */
    /* set by the query for begin(): per result column its comparison
     * affinity (-1 = none); NULL = unknown (compounds) */
    const int *aff;
    /* … and its collation (Collation; NULL = unknown) */
    const int *colls;
    /* … and the declared type of a column it is ("" for others; NULL =
     * unknown): PRAGMA table_info of a view */
    const char *const *decl;
    /* compounds: the column types SQLite gives a view of them (as they
     * are; NULL: from decl and aff) */
    const char *const *types;
};

/* outer: the enclosing query's context for subqueries, else NULL. */
bool run_select(Db *db, Select *s, RowSink *sink, DbError *err, EvalCtx *outer);
/* Dry-runs every subquery in e (and below) that has not run in this
 * statement, so that its errors (unknown names, column counts) are
 * reported even when no row ever needed it. ctx: the query e belongs to. */
bool check_unrun(EvalCtx *ctx, Expr *e);
/* aggouter.c: an aggregate call just bound: whose is it (Expr.agg_out)? */
bool agg_place(Expr *call, const BindScope *sc, DbError *err);
/* memo.c: q, a correlated subquery, reads column e of the enclosing query
 * depth levels out (noted when it binds), or what a query inside it reads.
 * memo_find: its result for these columns' current values, if kept; else,
 * once it ran, memo_keep keeps it (vals: in the statement arena). */
enum { OUTER_MAX = 4 };
void outer_note(struct Select *q, const Expr *e, int depth, Arena *a);
void outer_merge(struct Select *q, const struct Select *inner, Arena *a);
/* ctx's query and those around it give other results from run to run (random()). */
void outer_unsteady(const EvalCtx *ctx);
bool memo_find(EvalCtx *ctx, struct Select *q, const Value **vals, size_t *n);
void memo_keep(EvalCtx *ctx, struct Select *q, const Value *vals, size_t n);
/* Will it, for good, a result of n values? (Else the last one at most: it
 * forgets that before its values are written over.) */
bool memo_keeps(const EvalCtx *ctx, const struct Select *q, size_t n);
void memo_drop_last(const struct Select *q);
/* Binds the subqueries of ctx's query that did not run yet; false on an
 * unknown name in one. */
bool bind_unrun(EvalCtx *ctx);
/* where (not bound yet) with the terms that hold subqueries after all
 * others: those cost more, and the others may spare them (as in SQLite);
 * before them those on distances between vectors. */
Expr *costly_last(Arena *a, Expr *where);
/* HAVING's terms (bound) on GROUP BY terms alone: those that can find rows
 * become WHERE's, *keys are others, *rest what needs the aggregates
 * (having.c). */
void having_split(const EvalCtx *ctx, Select *s, Expr **keys, Expr **rest);
/* ---- compound.c ---- */
/* UNION [ALL] / INTERSECT / EXCEPT: w->compound is the first core. */
bool run_compound(Db *db, Select *w, RowSink *sink, DbError *err, EvalCtx *outer);
/* The affinities (-1: none) of the columns of a recursion whose cores are
 * bound: first and those after it. While they bound, its own columns had
 * the affinities OWN_COLUMN + their numbers. */
enum { OWN_COLUMN = 64 };
void compound_affinities(const Select *first, int ncols, int *affs, Arena *a);
/* For a compound or recursion whose cores are bound: per column the
 * collation that its duplicates and its order go by; the columns that w's
 * ORDER BY terms name (ref: one per term); a row's key for finding
 * duplicates (any: some collation is not BINARY). */
int *compound_colls(const Select *core, int ncols, Arena *a);
bool compound_terms(Arena *a, const Select *w, int ncols, const char *const *names, int *ref, DbError *err);
void compound_key(StrBuf *key, Arena *a, const Value *r, int ncols, const int *colls, bool any);

/* A top-level context over sl that can run subqueries. */
void eval_ctx_for(EvalCtx *ctx, Db *db, const SourceList *sl, DbError *err);

/* SELECT as a statement: rows go to out. */
bool exec_select(Db *db, Select *s, Output *out, DbError *err);

/* ---- keyed.c ---- */
/* Answers a SELECT of plain columns by rowid from the one row, and SELECT
 * count(*) FROM t; false: not such a statement (nothing was written). */
bool keyed_select(Db *db, const struct Stmt *st, Output *out);

/* ---- tablefunc.c ---- */
/* Runs the table function of a FROM item; returns a temporary table the
 * caller frees, or NULL with ctx->err set. */
Table *table_function(FromItem *it, EvalCtx *ctx);
/* The rows of a function that runs again for each row of other tables into
 * t, whose rows the caller has put away. False: not one that can. */
bool table_function_again(FromItem *it, EvalCtx *ctx, Table *t, bool *ok);
bool table_function_refills(const FromItem *it); /* (one that can) */
/* The error for a name that is no table-valued function; returns false. */
bool no_table_function(const FromItem *it, DbError *err);
/* pragma_<listing>: its kind (pragma.h), else -1. */
int pragma_kind_of(const char *name);
/* The columns of a table function's result, without rows (for a lateral
 * function before its first run); NULL for an unknown function. */
Table *table_function_shape(const FromItem *it);

/* ---- vindex.c ---- */
bool exec_create_vector_index(Db *db, VecIndexDef *d, Output *out, DbError *err);
bool exec_drop_index(Db *db, DropIndex *d, Output *out, DbError *err);
/* Drops the vector indexes of a table that is being dropped. */
void drop_table_indexes(Db *db, const char *table);
void vindex_rename_table(Db *db, const char *old_name, const char *new_name);
void vindex_txn_begin(Db *db);
void vindex_txn_end(Db *db, bool commit);
struct Dec;
/* The vector index definitions in the catalog record (store_write.c,
 * store.c). Decoding replaces the map's content; an index that stays
 * finds its built data again by its creation number (cacheset.h). */
void vindex_encode(const HashMap *vindexes, StrBuf *sb);
/* Commits (store_write.c): calls fn for each vector index that has data;
 * and the data of index seq of t for the file (ivf_file.h), if it is in
 * memory and up to date with this version of t (else false). */
void vindex_each(const HashMap *vindexes, void (*fn)(void *ud, const char *table, uint64_t seq), void *ud);
struct BlobOut;
bool vindex_encode_data(const Table *t, uint64_t seq, struct BlobOut *o);
enum { STORED_INDEX_ROWS = LARGE_TABLE_ROWS }; /* (catalog.h) */
bool vindex_decode(HashMap *out, struct Dec *d, Arena *a);

/* ---- upsert.c: RETURNING and ON CONFLICT ---- */
typedef struct RetRows {
    VEC(Row *) rows; /* the rows inserted, updated (new) or deleted, with a ref each */
} RetRows;
/* A changed row for RETURNING (if the statement has one). */
void ret_add(Db *db, Row *r);
void ret_free(RetRows *rr);
/* The names in RETURNING, checked before the statement changes anything;
 * whether a value of it can still fail on a row (the changes are undone
 * then). */
bool returning_check(Db *db, const Stmt *st, const char *table, DbError *err);
bool returning_may_fail(const Stmt *st);
/* The RETURNING rows (st->ret over rr) as the statement's result. */
bool returning_emit(Db *db, const Stmt *st, const char *table, RetRows *rr, Output *out, DbError *err);
/* The row of t that a new row (all columns; its rowid if known) conflicts
 * with under ON CONFLICT clause u (*hit NULL if none). */
/* Whether the names in DO UPDATE's expressions mean something. */
bool upsert_names(Db *db, Table *t, const struct Upsert *u, DbError *err);
bool upsert_find(Db *db, Table *t, const struct Upsert *u, const Value *row, bool rowid_known, int64_t rowid,
                 Row **hit, DbError *err);
/* What can be wrong with clause u whatever the rows are: its target, names. */
bool upsert_check(Db *db, Table *t, const struct Upsert *u, DbError *err);
/* May ins, an upsert, change t, a cold table, through a stand-in (cold_write.h)? */
bool upsert_stays_cold(Db *db, Table *t, const struct Insert *ins);
/* The key of t that u's target names, found by hash (NULL: the rowid); false with an error. */
bool upsert_key(const Table *t, const struct Upsert *u, const TableKey **key, DbError *err);
/* The row of t with row's key k (NULL: none), with this rowid. */
Row *row_with_key(Table *t, const TableKey *k, const Value *row, bool many);
Row *row_with_rowid(const Table *t, int64_t rowid);
/* DO UPDATE, bound for any number of rows; NULL with an error. */
typedef struct UpsertRun UpsertRun;
UpsertRun *upsert_run(Db *db, Table *t, const struct Upsert *u, DbError *err);
/* Do the subqueries in e read tables that the statement changes, t or, by a
 * view, perhaps one? */
bool upsert_reads_changing(const Db *db, const Table *t, const Expr *e);
/* The SET values for row old (excluded = proposed) into out[u->n]; *apply
 * false when the clause's WHERE rejects it. */
bool upsert_values(UpsertRun *x, const Value *old, int64_t old_rowid, const Value *proposed, int64_t prowid, Value *out, bool *apply, DbError *err);
/* An internal savepoint around one statement (upserts): undone on failure. */
void txn_stmt_begin(Db *db);
void txn_stmt_end(Db *db, bool ok);

/* ---- view.c ---- */
bool exec_create_view(Db *db, Stmt *st, const char *text, size_t len, Output *out, DbError *err);
bool exec_drop_view(Db *db, Stmt *st, Output *out, DbError *err);
/* The rows of a view for a FROM item (a statement temp table), or NULL. */
Table *view_open(Db *db, const Table *view, const FromItem *it, EvalCtx *ctx);
/* sources.c: runs a view's query into a statement temp table. */
bool view_run(Db *db, Select *s, Table **out, DbError *err);
/* "cannot modify v because it is a view" */
bool view_write_error(Db *db, const Table *t, uint32_t off, DbError *err);

/* ---- pragma.c ---- */
bool exec_pragma(Db *db, const PragmaStmt *pr, Output *out, DbError *err);

/* ---- alter.c ---- */
bool exec_alter_table(Db *db, AlterTable *al, const char *text, Output *out, DbError *err);
/* ---- alter_col.c ---- */
/* alter.c: every row of t anew after a column was added (its value in all of
 * them) or taken out (NULL) at place from; t has its new columns already. */
void alter_rows(Db *db, Table *t, int from, const Value *added);
bool alter_rename_column(Db *db, Table *t, const AlterTable *al, Output *out, DbError *err);
/* The forms of AlterCons (alter_cons.c); src: the source al's places count in. */
bool alter_constraint(Db *db, Table *t, const AlterTable *al, const char *src, Output *out, DbError *err);
/* t's CHECKs, generated columns and indexes, after its column
 * (or, with table, t itself) old got the name `to`. */
void alter_texts(Table *t, const char *old, bool table, const NewName *to);
bool alter_drop_column(Db *db, Table *t, const AlterTable *al, Output *out, DbError *err);
/* vindex.c helpers for DROP COLUMN */
const char *vindex_on_column(Db *db, const char *table, int col);
void vindex_shift_column(Db *db, const char *table, int col);
void vindex_free_all(Db *db);
void vindex_map_copy(HashMap *dst, const HashMap *src);
void vindex_map_copy_same(HashMap *dst, const HashMap *src); /* (dst: an empty map) */
/* … but not the indexes of TEMP tables; … and those out of from into to,
 * where cat has their tables (else they go). */
void vindex_map_copy_stored(HashMap *dst, const HashMap *src);
void vindex_temps_move(HashMap *from, HashMap *to, Catalog *cat);
void vindex_map_free(HashMap *m);
/* ROLLBACK TO: the vector indexes become a copy of snap (built index
 * data moves over from the current ones). */
void vindex_restore(Db *db, const HashMap *snap);
/* minidb_schema / --describe: the vector indexes (of table, or all if
 * NULL); fills at most max entries, returns how many there are. Strings
 * belong to the indexes (valid until the next DDL statement). */
typedef struct VecIndexInfo {
    const char *name, *table;
    int col;
    const char *metric, *method;
    uint64_t seq; /* creation order */
} VecIndexInfo;
/* The same search for a table whose rows are still in the file, from the
 * index stored there (vec_cold.c): the rows that can be among the k
 * nearest (WHERE tested) into the stand-in to. False: there is no stored
 * index, or it cannot answer this query well. */
bool vindex_cold_topk(Scan *sc, Table *t, Table *to, const Expr *where);
/* Is there a vector index for the search (Scan.topk_*)? Its creation
 * number and the stored data (NULL: none). */
struct DirEntry;
bool vindex_for_topk(Scan *sc, const Table *t, int *col, bool *l2, const Expr **q, uint64_t *seq,
                     const struct DirEntry **stored, const char **name, const char **method);
/* The distance call of an ORDER BY term: metric 0 = cosine, 1 = L2; the
 * column of the one source and the constant argument (vecscan.c). */
bool vec_distance_term(const Expr *e, const Source *src, int *metric, int *col, const Expr **q);
/* The candidates of a top-k on t.col through a vector index of method
 * ivf, ivf_est or ivf_probe with this metric (ivf.h ivf_search; *name =
 * the index, *method = its method; NULL: automatic clusters, searched
 * exactly); false when there is none or it cannot answer well (the caller
 * scans). sel: the share of rows the filter keeps,
 * about, rather more than less (1 = no filter); tests: its simple terms
 * (IvfMode.tests; may be NULL). */
struct IvfStats;
struct ColTests;
/* The rows without a distance (their vector is NULL, or zero for cosine)
 * are not among those: which of them the caller asks for, and gets at pos
 * (ascending). */
typedef struct VecNone {
    enum { NONE_NOT, NONE_ZERO, NONE_ALL } want; /* (NONE_ZERO: those that are not NULL) */
    uint32_t *pos;
    size_t n;
} VecNone;
bool vindex_topk(Db *db, const Table *t, int col, bool l2, const float *q, uint32_t dims, size_t k,
                 bool (*keep)(void *ud, uint32_t pos, bool *err), void *ud, double sel, const struct ColTests *tests,
                 Arena *a, uint32_t **pos, size_t *n, VecNone *none, const char **name, const char **method,
                 struct IvfStats *st);
/* All rows (positions, ascending) at most `within` from q, exactly, through
 * the index on t.col or its clusters; false: neither is there, or a scan is
 * better (many rows, a query far from all of them). */
bool vindex_within(Db *db, const Table *t, int col, bool l2, const float *q, uint32_t dims, double within, Arena *a,
                   uint32_t **pos, size_t *n);
/* How many rows that would read, and a few of them; false: it would not be used. */
bool vindex_within_look(Db *db, const Table *t, int col, bool l2, const float *q, uint32_t dims, double within, Arena *a, size_t *rows,
                        uint32_t **some, size_t *n);
/* w without its AND terms `column col IS NOT NULL` (NULL: nothing else is
 * left; *gone: there was one). */
/* Is w `col IS NOT NULL`? */
bool is_not_null(const Expr *w, int col);
const Expr *without_not_null(EvalCtx *ctx, const Expr *w, int col, bool *gone);
/* Automatic clusters (area vector_scan, method clusters; vclusters.c): a
 * table of many vectors gets the lists of an ivf index while it is loaded,
 * so that exact searches without an index (cosine) read a few of them
 * instead of every row. CREATE VECTOR INDEX takes them over, DROP INDEX
 * gives them back. grow: after an INSERT into t; there: whether there are
 * any; get: brought up to date, or NULL; take and give: under cs's build lock. */
struct CacheSet;
struct Ivf;
void vclusters_grow(Db *db, Table *t, int col);
/* The clusters (cosine) of a table too small to get them by itself, for a
 * join that searches it over and over. */
void vclusters_make(Table *t, int col);
/* The same for the data of t.col's vector indexes in memory; false: there
 * is none. ivf_grow: for one. (cs's build lock held.) */
bool vindex_grow(Db *db, struct CacheSet *cs, const Table *t, int col);
void vindex_sync(Db *db, struct CacheSet *cs, const Table *t, int col); /* ivf_sync all */
/* What searches through t's vector and keyword indexes need is made in memory. */
void indexes_prepare(Db *db, Table *t);
void ivf_grow(struct CacheSet *cs, struct Ivf **slot, const Table *t, int col, bool l2, bool codes);
/* At the end of an INSERT that noted db->loaded, when its own memory is
 * free again: what searches want to have (int8 copies, clusters). */
void vectors_loaded(Db *db);
/* When no statement comes: the rows that wait since then are placed. */
void vectors_idle(Db *db, bool (*stop)(void *), void *ud);
/* Area `index_numbers`, method `idle` (the default; MINIDB_INDEX_NUMBERS=create:
 * not): what CREATE VECTOR INDEX of the default method ivf_rank always
 * measures on its lists (the estimate's numbers, the slacks for 0.95 and
 * 0.99) is measured for the lists that a bulk load has made, when no input
 * has come for a moment after it (vectors_idle): an index that is created
 * while the table is still the same only takes them over; after any change
 * of the table, or for another method, they are thrown away and it
 * measures as without this (ivf.h ivf_ahead_begin, ivf_ahead_settle): an
 * index has the same numbers either way. stop (may be NULL) is asked now
 * and then while it measures (ivf.h ivf_stop_set); false: it said true,
 * and nothing of the measurement under way was kept. */
bool vindex_numbers_idle(void);
bool vindex_measure(const Table *t, int col, struct Ivf *ix, bool (*stop)(void *), void *ud);
bool vclusters_there(const Table *t, int col, bool l2);
struct Ivf *vclusters_get(const Table *t, int col, bool l2);
struct Ivf *vclusters_take(struct CacheSet *cs, int col, bool l2);
void vclusters_give(struct CacheSet *cs, int col, bool l2, struct Ivf *ix);
/* Whether vector scans keep an int8 copy of the column. */
bool vector_scan_codes(void);
size_t vindex_list(Db *db, const char *table, VecIndexInfo *out, size_t max);
/* The vector index on t.col with this metric (the first one): its name
 * and method; false if there is none. */
bool vindex_find(Db *db, const Table *t, int col, bool l2, const char **name, const char **method);
/* One of the first searches in t since it was read into memory, whose index is
 * still in the file: true a few times, if to take that and to make what goes
 * with it takes longer than a scan; always of a stand-in (cold.c). */
bool vindex_first_scan(Db *db, Table *t, int col, bool l2);
/* … as it was told in this statement: no int8 copy either. */
bool vindex_scan_now(const Table *t, int col);

/* ---- schema.c ---- */
/* minidb_schema: type, name, table_name, sql of every table and named
 * index (vector indexes included), tables by name, each followed by its
 * indexes. The sql is rebuilt from the catalog (so ALTER TABLE shows).
 * Caller frees the table. */
/* sqlite: as sqlite_schema / sqlite_master (tbl_name, rootpage, the automatic
 * indexes); temp: of the TEMP objects (sqlite_temp_schema), not the others. */
Table *schema_table(Db *db, bool sqlite, bool temp);
/* sqlite_sequence (sequence.c): the AUTOINCREMENT tables' largest rowids, of
 * one schema ('m', 't'; 0: temp if there is such a table); NULL: no
 * temp.sqlite_sequence. */
Table *sequence_table(Db *db, char schema);
/* Around a statement that changes it: if table is its name, it stands in
 * the catalog in between; keep: the tables get what is written there. */
bool sequence_open(Db *db, const char *table, char schema);
void sequence_close(Db *db, bool keep);
/* A name as SQL reads it back: in quotes if it has to be. */
void sb_name(StrBuf *sb, const char *s);
/* … always in quotes. */
void sb_quoted(StrBuf *sb, const char *s);
/* CREATE TABLE text of t (appended to sb). */
void schema_table_sql(StrBuf *sb, const Table *t);

/* An ORDER BY / GROUP BY term that names a result column by number, as
 * SQLite's sqlite3ExprIsInteger: an integer literal that fits 32 bits,
 * under any unary + or -. False for anything else (TRUE/FALSE, larger
 * integers, reals: plain constant expressions there). */
bool term_number(const Expr *e, int64_t *n);
/* "st", "nd", "rd", "th" for 0-based term i (error messages). */
static inline const char *nth(int i) { return i == 0 ? "st" : i == 1 ? "nd" : i == 2 ? "rd" : "th"; }

/* ---- cte.c ---- */
/* Whether WITH RECURSIVE c is a recursive CTE as SQLite reads it: an
 * initial select (one or more cores not naming c), then UNION [ALL] and
 * the cores that name c in their FROM. */
bool cte_is_recursive(const Cte *c);
bool has_window(const Expr *e); /* a window function in it (sources.c) */
/* Materializes it (SQLite's queue: ORDER BY, LIMIT, OFFSET of the
 * recursive select); NULL on error. The table goes to db->temps. With
 * lazy, the table starts empty and its rows come when a scan asks
 * (cte_gen_more): SQLite's outer LIMIT then ends a recursion that would
 * not end by itself. */
/* The n tables of a WITH come in sight; outer: the query around the one
 * that has it (Cte.outer). */
void ctes_push(Db *db, Cte *ctes, int n, const EvalCtx *outer);
/* Only the first n WITH tables are in sight from ctes_hide to ctes_show:
 * a WITH table's select or a view does not see those of its reader. */
typedef struct CtesHidden {
    size_t n, rest;
    Cte **kept;
} CtesHidden;
CtesHidden ctes_hide(Db *db, size_t n);
void ctes_show(Db *db, CtesHidden h);
/* Whether its rows depend on a row of a query around the WITH (known once
 * it ran); then so do the results of every query that reads it, up to the
 * one with the WITH. */
bool cte_correlated(const Cte *c);
void cte_reader_correlated(const Cte *c, const EvalCtx *reader);
Table *cte_recursive(Db *db, Cte *c, EvalCtx *ctx, bool lazy);
/* The table t (empty) that a query's only reader of its recursion c has: may it
 * get c's rows for another run of the query, all bound; it gets them. */
bool cte_can_again(const Cte *c, const Table *t);
bool cte_again(Cte *c, Table *t, EvalCtx *ctx);
/* More rows for t (a lazy recursive CTE result): true if at least one
 * was added; false at its end or on an error (*ok = false). */
bool cte_gen_more(Table *t, bool *ok);
/* The query that asks for them from now on. */
void cte_gen_reader(Table *t, EvalCtx *reader);

#endif
