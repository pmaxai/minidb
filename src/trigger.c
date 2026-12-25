/* Running triggers: see trigger.h. */
#include "trigger_int.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ast_copy.h"
#include "cacheset.h"
#include "cold.h"
#include "cold_write.h"
#include "embed.h"
#include "fkey.h"
#include "func_json.h"
#include "parser.h"
#include "store.h"
#include "temp.h"

/* Triggers (and actions of foreign keys) started by statements of others:
 * as deep as SQLite, but no deeper than fits the stack. */
enum { DEPTH_MAX = 1000, STACK_MOST = 5 << 20, ARENAS_KEPT = 16 };

/* A trigger parsed: only copies of it run. */
typedef struct TrigProg {
    char *sql; /* (def points into it) */
    bool temp; /* it may name TEMP tables */
    Arena a;
    const TriggerDef *def;
    uint64_t checked; /* 1 + Db.ddl when all it names was there */
} TrigProg;

/* What the session keeps for triggers. */
struct Trig {
    VEC(TrigProg *) progs;
    VEC(const TrigProg *) running; /* innermost last */
    VEC(Arena *) arenas; /* of the statements inside others, by depth (NULL: none yet) */
    int depth;
    uintptr_t base; /* the stack where depth is 0 */
    bool ignored; /* RAISE(IGNORE) ends the running trigger, not the statement */
};

static struct Trig *state(Db *db) {
    if (!db->trig) db->trig = xcalloc(1, sizeof *db->trig);
    return db->trig;
}

void trig_free(Db *db) {
    struct Trig *g = db->trig;
    if (!g) return;
    for (size_t i = 0; i < g->progs.len; i++) {
        arena_free(&g->progs.items[i]->a);
        free(g->progs.items[i]->sql);
        free(g->progs.items[i]);
    }
    vec_free(&g->progs);
    vec_free(&g->running);
    for (size_t i = 0; i < g->arenas.len; i++) {
        if (g->arenas.items[i]) arena_free(g->arenas.items[i]);
        free(g->arenas.items[i]);
    }
    vec_free(&g->arenas);
    free(g);
    db->trig = NULL;
}

static bool same(const char *a, const char *b) { return ascii_casecmp_n(a, strlen(a), b, strlen(b)) == 0; }

static TrigProg *program(Db *db, const char *sql, const char *name, bool temp, DbError *err) {
    struct Trig *g = state(db);
    for (size_t i = 0; i < g->progs.len; i++) {
        if (g->progs.items[i]->temp == temp && strcmp(g->progs.items[i]->sql, sql) == 0) return g->progs.items[i];
    }
    TrigProg *p = xcalloc(1, sizeof *p);
    p->sql = xstrndup(sql, strlen(sql));
    p->temp = temp;
    arena_init(&p->a, 16 * 1024);
    DbError perr = {0};
    const Stmt *st = parse_kept(&p->a, p->sql, temp, &perr);
    if (!st || st->kind != ST_CREATE_TRIGGER) {
        arena_free(&p->a);
        free(p->sql);
        free(p);
        db_error(err, "internal_error", ERR_AT_STATEMENT, "the definition of trigger %s cannot be read", name);
        return NULL;
    }
    p->def = st->trigger;
    vec_push(&g->progs, p);
    return p;
}

static bool sets_one_of(const Update *u, const TriggerDef *d) {
    for (int i = 0; i < u->n; i++) {
        for (int k = 0; k < d->ncols; k++) {
            if (same(u->cols[i], d->cols[k])) return true;
        }
    }
    return !d->ncols;
}

/* What the statements of a trigger start in turn, and so on: whether all
 * that these name is there, too, is asked before anything runs. */
static bool starts_ok(Db *db, const TriggerDef *d, DbError *err) {
    TrigSet s;
    for (int i = 0; i < d->nbody; i++) {
        const Stmt *st = d->body[i];
        if (st->kind == ST_SELECT) continue;
        const char *name = st->insert ? st->insert->table : st->update ? st->update->table : st->del->table;
        const Table *t = table_def_in(db, name, 0);
        if (t && (!trig_set(db, t, st->kind, st->update, &s, err) || (st->insert && !trig_set_upserts(db, t, st->insert, &s, err)))) return false;
    }
    return true;
}

/* Those on t that table `from` keeps, the newest first; the session's own on
 * a stored table the oldest first (as SQLite's list of them comes out). */
static bool set_from(Db *db, const Table *t, const Table *from, StmtKind event, const Update *u, TrigSet *s, DbError *err) {
    const size_t n = from->triggers.len;
    for (size_t i = 0; i < n; i++) {
        const Trigger *x = &from->triggers.items[from == t ? n - 1 - i : i];
        if (x->event != (int)event || (x->on && !same(x->on, t->name))) continue;
        TrigProg *p = program(db, x->sql, x->name, from->temp, err);
        if (!p) return false;
        if (u && !sets_one_of(u, p->def)) continue;
        if (p->checked != db->ddl + 1) {
            if (!trigger_names_ok(db, t, from->temp, x, err)) return false;
            p->checked = db->ddl + 1; /* (they may start each other) */
            if (!starts_ok(db, p->def, err)) {
                p->checked = 0;
                return false;
            }
        }
        s->at[p->def->time][s->n[p->def->time]++] = p;
    }
    return true;
}

bool trig_set(Db *db, const Table *t, StmtKind event, const Update *u, TrigSet *s, DbError *err) {
    const Table *own = temp_triggers(db); /* (the session's come first) */
    const size_t most = t->triggers.len + (own ? own->triggers.len : 0) + 1;
    memset(s, 0, sizeof *s);
    for (int time = 0; time < 3; time++) s->at[time] = arena_alloc(&db->stmt_arena, sizeof *s->at[time] * most);
    return (!own || set_from(db, t, own, event, u, s, err)) && set_from(db, t, t, event, u, s, err);
}

bool trig_set_upserts(Db *db, const Table *t, const Insert *ins, TrigSet *s, DbError *err) {
    memset(s, 0, sizeof *s);
    for (int k = 0; k < ins->nups; k++) {
        const Update u = {.cols = ins->ups[k].cols, .n = ins->ups[k].n};
        TrigSet one;
        if (!ins->ups[k].do_update) continue;
        if (!trig_set(db, t, ST_UPDATE, &u, &one, err)) return false;
        if (trig_any(&one)) *s = one;
    }
    return true;
}

bool trig_none(Db *db, const Table *t, const Stmt *st) {
    if (!has_triggers(db, t)) return true;
    TrigSet s;
    DbError err = {0}; /* (the statement finds it, too) */
    if (!trig_set(db, t, st->kind, st->update, &s, &err) || trig_any(&s)) return false;
    return !st->insert || (trig_set_upserts(db, t, st->insert, &s, &err) && !trig_any(&s));
}

/* ---- a statement inside another ---- */

void nest_begin(Db *db, Nest *n, bool ret) {
    struct Trig *g = state(db);
    if ((size_t)g->depth == g->arenas.len) vec_push(&g->arenas, NULL);
    Arena **own = &g->arenas.items[g->depth++];
    if (!*own) {
        *own = xmalloc(sizeof **own);
        arena_init(*own, 32 * 1024);
    }
    *n = (Nest){db->stmt_arena, db->xpaths, db->temps, db->ctes, db->sub_groups, db->memo, db->steady, db->cold_uses, cache_held(), db->ret, db->plan};
    db->stmt_arena = **own;
    db->xpaths = NULL;
    memset(&db->temps, 0, sizeof db->temps);
    memset(&db->ctes, 0, sizeof db->ctes);
    memset(&db->sub_groups, 0, sizeof db->sub_groups);
    db->memo = db->steady = false;
    if (!ret) db->ret = NULL;
    db->plan = NULL;
    json_statement_start(); /* (marks are addresses of texts, which come again) */
}

void nest_end(Db *db, Nest *n) {
    struct Trig *g = db->trig;
    for (size_t i = 0; i < db->temps.len; i++) table_free(db->temps.items[i]);
    vec_free(&db->temps);
    sub_groups_free(db);
    vec_free(&db->sub_groups);
    vec_free(&db->ctes);
    embed_prefetch_clear();
    cold_nest_end(db, n->colds);
    cache_end_to(n->caches);
    json_statement_start();
    arena_reset(&db->stmt_arena);
    Arena *own = g->arenas.items[--g->depth];
    *own = db->stmt_arena;
    db->stmt_arena = n->arena;
    db->xpaths = n->xpaths;
    db->temps = n->temps;
    db->ctes = n->ctes;
    db->sub_groups = n->groups;
    db->memo = n->memo;
    db->steady = n->steady;
    db->ret = n->ret;
    db->plan = n->plan;
    if (g->depth >= ARENAS_KEPT) { /* (a deep one is rare) */
        arena_free(own);
        free(own);
        g->arenas.items[g->depth] = NULL;
    }
}

/* ---- the statements of a trigger ---- */

bool trig_raise(Db *db, const Value *argv, int argc, DbError *err) {
    struct Trig *g = db->trig;
    if (!g || !g->running.len) {
        db_error(err, "syntax_error", ERR_AT_STATEMENT, "RAISE() may only be used within a trigger-program");
        return false;
    }
    const char what = argv[0].type == VT_TEXT && argv[0].n ? argv[0].u.s[0] : 'A';
    g->ignored = what == 'I' || what == 'i';
    db->failed = what == 'R' || what == 'r' ? OC_ROLLBACK : what == 'F' || what == 'f' ? OC_FAIL : OC_ABORT;
    const Value text = argc > 1 ? value_to_text(&db->stmt_arena, argv[1]) : v_null();
    db_error(err, "check_violation", ERR_AT_STATEMENT, "%.*s", text.type == VT_TEXT ? (int)text.n : 0, text.type == VT_TEXT ? text.u.s : "");
    const TriggerDef *d = g->running.items[g->running.len - 1]->def;
    db_error_hint(err, "trigger %s on %s refused the row with RAISE; see its text in minidb_schema", d->name, d->table);
    return false;
}

static bool step(Db *db, Stmt *st, OnConflict oc, DbError *err) {
    Output none;
    out_init(&none, NULL, true);
    ctes_push(db, st->ctes, st->nctes, NULL);
    bool ok;
    if (st->kind == ST_SELECT) {
        ok = exec_select(db, st->select, &none, err);
    } else {
        /* (what the statement that started it says about conflicts counts here, too) */
        if (oc != OC_NONE && st->insert) st->insert->conflict = oc;
        if (oc != OC_NONE && st->update) st->update->conflict = oc;
        Table *cold = cold_write_begin(db, st, true);
        ok = st->kind == ST_INSERT   ? exec_insert(db, st, &none, err)
             : st->kind == ST_UPDATE ? exec_update(db, st->update, st->off, &none, err)
                                     : exec_delete(db, st->del, &none, err);
        if (ok) db->last_changes = none.changes, db->total_changes += none.changes;
        db->noted = NULL;
        if (table_sort_pending()) db_sort_tables(db);
        if (cold) cold_write_done(db, cold, ok);
    }
    out_free(&none);
    return ok;
}

static bool holds(Db *db, const Expr *when, bool *yes, DbError *err) {
    *yes = true;
    if (!when) return true;
    Expr *e = (Expr *)when;
    EvalCtx ctx;
    eval_ctx_for(&ctx, db, NULL, err);
    Value v;
    if (!bind_expr(e, NULL, err) || !eval_expr(&ctx, e, &v)) return false;
    *yes = value_truth(v) == 1;
    return true;
}

static bool run_program(Db *db, const TrigProg *p, const TrigRow *nw, const TrigRow *old, OnConflict oc, DbError *err) {
    Nest n;
    nest_begin(db, &n, false);
    bool yes;
    bool ok = holds(db, ast_copy_expr(&db->stmt_arena, p->def->when, nw, old), &yes, err);
    nest_end(db, &n);
    for (int i = 0; i < p->def->nbody && ok && yes; i++) {
        nest_begin(db, &n, false);
        ok = step(db, ast_copy(&db->stmt_arena, p->def->body[i], nw, old), oc, err);
        nest_end(db, &n);
    }
    return ok;
}

static bool room_for_more(const struct Trig *g, DbError *err) {
    const char here = 0;
    const uintptr_t at = (uintptr_t)&here, used = at > g->base ? at - g->base : g->base - at;
    if (g->running.len < DEPTH_MAX && used < STACK_MOST) return true;
    db_error(err, "too_complex", ERR_AT_STATEMENT, "too many levels of trigger recursion");
    db_error_hint(err, "triggers (and ON DELETE, ON UPDATE of foreign keys) may start each other at most %zu levels deep here", g->running.len);
    return false;
}

bool trig_enter(Db *db, DbError *err) {
    struct Trig *g = state(db);
    const char here = 0;
    if (!g->depth) g->base = (uintptr_t)&here;
    if (!room_for_more(g, err)) return false;
    vec_push(&g->running, NULL);
    return true;
}

void trig_leave(Db *db) { db->trig->running.len--; }

/* A failed statement of p: where, and as SQLite says it. */
static void place_error(const TrigProg *p, DbError *err) {
    if (!err->set) db_error(err, "internal_error", ERR_AT_STATEMENT, "statement failed");
    if (!p->temp && strncmp(err->message, "no such table: ", 15) == 0 && !strstr(err->message, "main.")) {
        char what[sizeof err->message];
        snprintf(what, sizeof what, "%s", err->message + 15);
        snprintf(err->message, sizeof err->message, "no such table: main.%.200s", what);
    }
    if (err->off != ERR_AT_STATEMENT) { /* (a place in the trigger's text) */
        err->off = ERR_AT_STATEMENT;
        const size_t had = strlen(err->hint);
        char was[sizeof err->hint];
        memcpy(was, err->hint, had + 1);
        db_error_hint(err, "in trigger %s of %s%s%s", p->def->name, p->def->table, had ? ": " : "", was);
    }
}

/* The triggers of one time for one row. *skip: RAISE(IGNORE), the row is
 * left as it is. */
bool trig_fire(Db *db, const TrigSet *s, TrigTime time, const TrigRow *nw, const TrigRow *old, OnConflict oc, bool *skip, DbError *err) {
    struct Trig *g = state(db);
    *skip = false;
    const int64_t last = db->last_insert_rowid, changes = db->last_changes;
    bool ok = true;
    for (int i = 0; i < s->n[time] && ok; i++) {
        const TrigProg *p = s->at[time][i];
        bool busy = false;
        for (size_t k = 0; k < g->running.len; k++) busy |= g->running.items[k] == p;
        if (busy) continue;
        if (!room_for_more(g, err)) return false;
        vec_push(&g->running, p);
        ok = run_program(db, p, nw, old, oc, err);
        g->running.len--;
        db->last_insert_rowid = last;
        db->last_changes = changes;
        if (!ok) place_error(p, err);
    }
    if (!ok && g->ignored) {
        g->ignored = false;
        db->failed = OC_NONE;
        memset(err, 0, sizeof *err);
        *skip = ok = true;
    }
    return ok;
}

/* What NEW or OLD stands for: a row of t. */
TrigRow trig_row(Db *db, const Table *t, const Value *vals, Value rowid) {
    Arena *a = &db->stmt_arena;
    const char **names = arena_alloc(a, sizeof *names * (size_t)(t->ncols + 1));
    int *colls = arena_alloc(a, sizeof *colls * (size_t)(t->ncols + 1));
    for (int i = 0; i < t->ncols; i++) {
        names[i] = arena_strndup(a, t->cols[i].name, strlen(t->cols[i].name));
        colls[i] = t->cols[i].coll;
    }
    return (TrigRow){t->ncols, names, vals, colls, !t->norowid, rowid, t->ipk};
}

bool trig_action(Db *db, const Table *t, const char *text, const Row *old, const Row *now, DbError *err) {
    struct Trig *g = state(db);
    char name[] = "foreign key";
    const TrigProg *p = program(db, text, name, t->temp, err);
    if (!p || !room_for_more(g, err)) return false;
    Nest n; /* (for the names) */
    nest_begin(db, &n, false);
    const TrigRow was = trig_row(db, t, old->vals, v_int(old->rowid));
    const TrigRow nw = now ? trig_row(db, t, now->vals, v_int(now->rowid)) : (TrigRow){0};
    const int64_t last = db->last_insert_rowid, changes = db->last_changes;
    vec_push(&g->running, p);
    const bool ok = run_program(db, p, now ? &nw : NULL, &was, OC_ABORT, err);
    g->running.len--;
    db->last_insert_rowid = last;
    db->last_changes = changes;
    if (!ok) place_error(p, err);
    nest_end(db, &n);
    return ok;
}

/* A statement that changes row after row: all or nothing, but for OR FAIL
 * (one inside others goes with the outermost). */
void trig_start(Db *db) {
    struct Trig *g = state(db);
    if (g->depth) return;
    const char here = 0;
    g->base = (uintptr_t)&here;
    fk_open(db);
    txn_stmt_begin(db);
}

bool trig_finish(Db *db, bool ok, long long changes, Output *out, DbError *err) {
    if (!db->trig->depth) ok = fk_end(db, ok, err);
    const bool stay = !ok && db->failed == OC_FAIL;
    db->partial |= stay; /* (of no row, the triggers may have changed something) */
    if (ok) out_changes(out, changes);
    else out->changes = changes;
    return ok;
}
