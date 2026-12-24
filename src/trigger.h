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

#include "insert_int.h"

/* The triggers of t that an event starts, by TrigTime, newest first (in the
 * statement's arena). */
typedef struct TrigSet {
    const struct TrigProg **at[3];
    int n[3];
} TrigSet;
/* u: an UPDATE's (for UPDATE OF), else NULL. False: a text is damaged. */
bool trig_set(Db *db, const Table *t, StmtKind event, const Update *u, TrigSet *s, DbError *err);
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
    bool memo;
    struct RetRows *ret;
    __typeof__(((Db *)0)->plan) plan;
} Nest;
void nest_begin(Db *db, Nest *n, bool ret);
void nest_end(Db *db, Nest *n);

/* ---- trigger_ddl.c ---- */
bool exec_create_trigger(Db *db, const Stmt *st, const char *text, Output *out, DbError *err);
bool exec_drop_trigger(Db *db, const Stmt *st, Output *out, DbError *err);
/* Before t is renamed: its triggers' texts for the new name. False: a
 * trigger's statements name it (they are not rewritten). */
bool triggers_rename_table(Db *db, Table *t, const char *new_name, uint32_t off, DbError *err);
/* Before column name of t is renamed or dropped: no trigger may name it. */
bool triggers_drop_ok(Db *db, const Table *t, const char *column, uint32_t off, DbError *err);

#endif
