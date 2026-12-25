/* Triggers (lang_createtrigger.html). A table (or view) keeps its triggers'
 * CREATE TRIGGER texts (Table.triggers); the session keeps them parsed
 * (Db.trig), and every row a statement changes runs copies of their
 * statements with the row's values in place of NEW.column and OLD.column
 * (ast_copy.h).
 *
 * A table with triggers for what a statement does is changed row by row, in
 * a savepoint of the statement's own: the row's BEFORE triggers, the change
 * itself (the same code as without triggers, for one row), its AFTER
 * triggers. As in SQLite the newest trigger runs first, a trigger does not
 * start again while it runs (recursive_triggers is off), changes() counts
 * the statement's own rows only, and rows that OR REPLACE deletes start no
 * DELETE triggers.
 *
 * A statement of a trigger is run as one of its own inside the other: the
 * parts of Db that belong to the running statement are put aside (Nest),
 * its memory comes from an arena that is emptied after each row. */
#ifndef MINIDB_TRIGGER_H
#define MINIDB_TRIGGER_H

#include "ast_copy.h"
#include "insert_int.h"

/* The triggers of t that an event starts, by TrigTime, newest first (in the
 * statement's arena). */
typedef struct TrigSet {
    const struct TrigProg **at[3];
    int n[3];
} TrigSet;
/* u: an UPDATE's (for UPDATE OF), else NULL. False: a text is damaged. */
bool trig_set(Db *db, const Table *t, StmtKind event, const Update *u, TrigSet *s, DbError *err);
/* … of the DO UPDATEs of an INSERT (just whether there are any). */
bool trig_set_upserts(Db *db, const Table *t, const Insert *ins, TrigSet *s, DbError *err);
/* No trigger that st starts is on t. */
bool trig_none(Db *db, const Table *t, const Stmt *st);
static inline bool trig_any(const TrigSet *s) { return s->n[0] + s->n[1] + s->n[2] > 0; }

/* INSERT, UPDATE and DELETE on a table with triggers for them. b: the rows
 * as insert_store takes them. */
bool trig_insert(Db *db, InsertBuf *b, const TrigSet *s, Output *out, DbError *err);
bool trig_update(Db *db, Update *u, const TrigSet *s, uint32_t off, Output *out, DbError *err);
bool trig_delete(Db *db, Delete *d, const TrigSet *s, Output *out, DbError *err);
/* … on a view with INSTEAD OF triggers for them. */
bool trig_view_insert(Db *db, const Insert *ins, const TrigSet *s, uint32_t off, Output *out, DbError *err);
bool trig_view_update(Db *db, Update *u, const TrigSet *s, uint32_t off, Output *out, DbError *err);
bool trig_view_delete(Db *db, Delete *d, const TrigSet *s, Output *out, DbError *err);
void trig_free(Db *db);

/* What a foreign key does to other rows (fkey.c): the statements of text (a
 * CREATE TRIGGER on t), once, for a row that changed or went (now NULL).
 * Unlike a trigger it may start while it runs (a tree is deleted by one). */
bool trig_action(Db *db, const Table *t, const char *text, const Row *old, const Row *now, DbError *err);

/* As if a trigger ran (what goes on from table to table without one): false
 * if that is too deep. */
bool trig_enter(Db *db, DbError *err);
void trig_leave(Db *db);

/* A statement inside another: what belongs to the outer one waits in n.
 * ret: the rows changed are still the outer statement's (RETURNING). */
typedef struct Nest {
    Arena arena;
    struct BoundPaths *xpaths;
    __typeof__(((Db *)0)->temps) temps;
    __typeof__(((Db *)0)->ctes) ctes;
    __typeof__(((Db *)0)->sub_groups) groups;
    bool memo, steady;
    uint64_t colds; /* cold_nest_end, cache_end_to */
    size_t caches;
    struct RetRows *ret;
    __typeof__(((Db *)0)->plan) plan;
} Nest;
void nest_begin(Db *db, Nest *n, bool ret);
void nest_end(Db *db, Nest *n);

/* ---- trigger_ddl.c ---- */
/* The table (or view) that keeps the trigger called name, and its place
 * there. */
Table *trigger_find(Db *db, const char *name, size_t *at);
void trigger_remove(Table *t, size_t at);
bool exec_create_trigger(Db *db, const Stmt *st, const char *text, Output *out, DbError *err);
bool exec_drop_trigger(Db *db, const Stmt *st, Output *out, DbError *err);
/* ---- trigger_names.c ---- */
/* Whether all that trigger tr on table of names is there. */
bool trigger_names_ok(Db *db, const Table *of, bool temp, const Trigger *tr, DbError *err);
/* Before column col of t (col -1: t itself) is called new_name: every
 * trigger's text says so, its own table's or that of others. False if one
 * does not bind (nothing is changed). */
bool triggers_rename(Db *db, const Table *t, int col, const NewName *to, DbError *err);
/* Whether no trigger names column col of t. */
bool triggers_drop_ok(Db *db, const Table *t, int col, uint32_t off, DbError *err);
bool triggers_exist(Db *db);
/* Whether every trigger binds; `when` goes into the error. */
bool triggers_bind(Db *db, const char *when, DbError *err);
/* NEW or OLD without a row: t's names (a view's, too), all NULL. */
bool trig_no_row(Db *db, const Table *t, TrigRow *r, DbError *err);

#endif
