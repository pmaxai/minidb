/* Running triggers: see trigger.h. */
#include "trigger.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ast_copy.h"
#include "cacheset.h"
#include "cold.h"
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
        const Table *t = db_table(db, name);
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
        ok = st->kind == ST_INSERT   ? exec_insert(db, st, &none, err)
             : st->kind == ST_UPDATE ? exec_update(db, st->update, st->off, &none, err)
                                     : exec_delete(db, st->del, &none, err);
        if (ok) db->last_changes = none.changes, db->total_changes += none.changes;
        if (table_sort_pending()) db_sort_tables(db);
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
static bool fire(Db *db, const TrigSet *s, TrigTime time, const TrigRow *nw, const TrigRow *old, OnConflict oc, bool *skip, DbError *err) {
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

/* ---- the rows of a statement ---- */

/* What NEW or OLD stands for: a row of t. */
static TrigRow row_of(Db *db, const Table *t, const Value *vals, Value rowid) {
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
    const TrigRow was = row_of(db, t, old->vals, v_int(old->rowid));
    const TrigRow nw = now ? row_of(db, t, now->vals, v_int(now->rowid)) : (TrigRow){0};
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

/* The change of one row is over: the table may be sorted again. */
static void settle(Db *db) {
    if (table_sort_pending()) db_sort_tables(db);
}

static Table *writable(Db *db, const char *name, DbError *err) {
    Table *t = db_table(db, name);
    if (t) return table_for_write(db, t);
    db_error(err, "no_such_table", ERR_AT_STATEMENT, "no such table: %s", name);
    return NULL;
}

/* A statement that changes row after row: all or nothing, but for OR FAIL
 * (one inside others goes with the outermost). */
static void start(Db *db) {
    struct Trig *g = state(db);
    if (g->depth) return;
    const char here = 0;
    g->base = (uintptr_t)&here;
    fk_open(db);
    txn_stmt_begin(db);
}

static bool finish(Db *db, bool ok, long long changes, Output *out, DbError *err) {
    if (!db->trig->depth) ok = fk_end(db, ok, err);
    const bool stay = !ok && db->failed == OC_FAIL;
    db->partial |= stay; /* (of no row, the triggers may have changed something) */
    if (ok) out_changes(out, changes);
    else out->changes = changes;
    return ok;
}

/* The row as a BEFORE INSERT trigger sees it: defaults and generated
 * columns are there, a rowid still to be found is -1. check: NOT NULL and
 * CHECK, too. */
static bool new_row(Db *db, const InsertBuf *b, const Value *raw, bool check, TrigRow *nw, DbError *err) {
    Arena *a = &db->stmt_arena;
    const Table *t = b->t;
    InsertBuf one = *b;
    memset(&one.rows, 0, sizeof one.rows);
    Value *full = arena_alloc_raw(a, sizeof(Value) * (size_t)(t->ncols + 1));
    memcpy(full, raw, sizeof(Value) * (size_t)(t->ncols + 1));
    vec_push(&one.rows, full);
    SourceList sl;
    Source src;
    Cons cs;
    const bool ok = single_source(db, t->name, 0, b->off, &sl, &src, err) && cons_prepare(db, b->t, &sl, &cs, err) && insert_fill(&one, &cs, err);
    vec_free(&one.rows);
    int64_t rowid = -1;
    const bool known = ok && insert_rowid(b, raw, full, &rowid);
    if (t->ipk >= 0 && !known) {
        full[t->ipk] = v_int(-1);
        if (ok && cs.late && !cons_late(&cs, full, -1, b->off, err)) return false;
    }
    *nw = row_of(db, t, full, v_int(rowid));
    if (!ok || !check || cons_row_checks(&cs, full, rowid, b->ins->conflict, b->off, err)) return ok;
    db->failed = cs.failed;
    return false;
}

static Expr *rowid_of(Arena *a, const char *table, uint32_t off) {
    Expr *e = arena_alloc(a, sizeof *e);
    *e = (Expr){.kind = EX_COLUMN, .name = OWN_ROWID, .table = table, .off = off};
    return e;
}

static Expr *is_rowid(Arena *a, int64_t rowid, uint32_t off) {
    Expr *key = arena_alloc(a, sizeof *key), *eq = arena_alloc(a, sizeof *eq);
    *key = (Expr){.kind = EX_LITERAL, .lit = v_int(rowid), .off = off};
    *eq = (Expr){.kind = EX_BINARY, .op = OP_EQ, .a = rowid_of(a, NULL, off), .b = key, .off = off};
    return eq;
}

/* The new row b has gets the rowid it would get now (rows go first, and
 * then another would be free). */
static void fix_rowid(InsertBuf *b) {
    Table *t = b->t;
    const int64_t rowid = t->rows.len || t->autoinc ? t->last_rowid + 1 : 1;
    b->rows.items[0][t->ipk >= 0 ? t->ipk : t->ncols] = v_int(rowid);
    if (t->ipk >= 0) return;
    int *target = arena_alloc(b->a, sizeof *target * (size_t)(b->ntarget + 1));
    memcpy(target, b->target, sizeof *target * (size_t)b->ntarget);
    target[b->ntarget] = t->ncols;
    bool *again = arena_alloc(b->a, (size_t)b->ntarget + 1);
    if (b->again) memcpy(again, b->again, (size_t)b->ntarget);
    b->target = target, b->again = again;
    b->ntarget++;
}

/* OR REPLACE where foreign keys mean the table: the rows in the way of b's
 * one go first, each followed by what ON DELETE does, in SQLite's order: by
 * the rowid, then by the keys, the newest first. A row that is in the way
 * after that (an action's trigger stored it) is an error. */
static bool make_way(Db *db, InsertBuf *b, Insert *ins, const char *name, DbError *err) {
    struct RetRows *ret = db->ret;
    int64_t rowid = 0;
    const bool known = insert_rowid(b, b->rows.items[0], b->rows.items[0], &rowid);
    bool ok = true, first = true, others = false;
    for (size_t x = 0; x < b->t->xindexes.len; x++) others |= b->t->xindexes.items[x].unique; /* (left to insert_store) */
    db->ret = NULL;
    for (size_t k = b->t->keys.len + 1; ok && k-- > 0;) { /* (the last: the rowid) */
        TrigRow nw;
        ok = new_row(db, b, b->rows.items[0], first, &nw, err);
        if (!ok) break;
        const Row *hit = k < b->t->keys.len ? row_with_key(b->t, &b->t->keys.items[k], nw.vals, false)
                         : known ? row_with_rowid(b->t, rowid) : NULL;
        if (!hit) continue;
        for (int c = 0; first && c < b->t->ncols; c++) { /* (REPLACE stores the DEFAULT for a NULL that may not be) */
            if (b->t->cols[c].not_null && c != b->t->ipk && b->rows.items[0][c].type == VT_NULL) b->rows.items[0][c] = nw.vals[c];
        }
        if (first && !known && b->t->last_rowid < INT64_MAX) fix_rowid(b);
        first = false;
        Delete one = {.table = name, .table_off = b->off, .where = is_rowid(b->a, hit->rowid, b->off)};
        Output count;
        out_init(&count, NULL, true);
        ok = delete_rows(db, &one, &count, err);
        out_free(&count);
        settle(db);
        ok = ok && fk_actions(db, false, err) && (b->t = writable(db, name, err)) != NULL;
    }
    if (!first && !others) ins->conflict = OC_ABORT;
    db->ret = ret;
    return ok;
}

bool trig_insert(Db *db, InsertBuf *b, const TrigSet *s, Output *out, DbError *err) {
    const Insert *ins = b->ins;
    const char *name = arena_strndup(b->a, b->t->name, strlen(b->t->name));
    /* (values may lie in rows that a trigger deletes) */
    for (size_t r = 0; r < b->rows.len; r++) {
        for (int c = 0; c <= b->t->ncols; c++) b->rows.items[r][c] = value_copy(b->a, b->rows.items[r][c]);
    }
    long long changes = 0;
    bool ok = true;
    /* (each row binds ON CONFLICT's clauses to the table as it is then) */
    Insert head = *ins;
    head.rows = NULL, head.lits = NULL, head.select = NULL;
    start(db);
    for (size_t r = 0; r < b->rows.len && ok; r++) {
        Nest n;
        nest_begin(db, &n, true);
        Arena *a = &db->stmt_arena;
        InsertBuf one = *b;
        one.a = a;
        Insert *own = ast_copy_insert(a, &head);
        one.ins = own;
        one.t = writable(db, name, err);
        ok = one.t != NULL;
        memset(&one.rows, 0, sizeof one.rows);
        memset(&one.given, 0, sizeof one.given);
        bool skip = false;
        if (ok) {
            const size_t w = sizeof(Value) * (size_t)(one.t->ncols + 1);
            vec_push(&one.rows, memcpy(arena_alloc_raw(a, w), b->rows.items[r], w));
            if (b->given.len) vec_push(&one.given, b->given.items[r]);
        }
        if (ok && s->n[TR_BEFORE]) {
            TrigRow nw;
            ok = new_row(db, &one, one.rows.items[0], false, &nw, err) && fire(db, s, TR_BEFORE, &nw, NULL, ins->conflict, &skip, err);
            if (ok && !skip) ok = (one.t = writable(db, name, err)) != NULL;
        }
        const bool replaces = ins->conflict == OC_REPLACE || (ins->conflict == OC_NONE && b->t->conflicts);
        if (ok && !skip && replaces && fk_noting(db)) ok = make_way(db, &one, own, name, err);
        if (ok && !skip) {
            Output count;
            out_init(&count, NULL, true);
            one.stored = 0;
            ok = ins->nups ? insert_upsert(db, &one, &count, err) : insert_store(db, &one, &count, err);
            changes += count.changes;
            const bool stored = ins->nups ? one.stored > 0 : count.changes > 0;
            const int64_t at = db->stored_rowid;
            out_free(&count);
            settle(db);
            ok = ok && fk_actions(db, false, err);
            Row *row = ok && stored && s->n[TR_AFTER] ? row_with_rowid(db_table(db, name), at) : NULL;
            if (row) {
                row_ref(row);
                const Table *t = db_table(db, name);
                const TrigRow nw = row_of(db, t, row->vals, v_int(row->rowid));
                ok = fire(db, s, TR_AFTER, &nw, NULL, ins->conflict, &skip, err);
                row_unref(row);
            }
        }
        vec_free(&one.rows);
        vec_free(&one.given);
        nest_end(db, &n);
    }
    return finish(db, ok, changes, out, err);
}

typedef struct Found {
    VEC(int64_t) ids;
} Found;

static bool found_begin(RowSink *k, int ncols, const char *const *names) {
    (void)k, (void)ncols, (void)names;
    return true;
}

static bool found_row(RowSink *k, const Value *vals) {
    Found *f = k->ud;
    if (vals[0].type == VT_INT) vec_push(&f->ids, vals[0].u.i);
    return true;
}

static int by_id(const void *a, const void *b) {
    const int64_t x = *(const int64_t *)a, y = *(const int64_t *)b;
    return (x > y) - (x < y);
}

/* The rowids of the rows WHERE keeps, ascending (as SQLite goes through
 * them when a table has triggers). */
static bool find_rows(Db *db, const char *table, const char *alias, char schema, uint32_t off, const Expr *where, Found *f, DbError *err) {
    Nest n;
    nest_begin(db, &n, false);
    Arena *a = &db->stmt_arena;
    ResultCol col = {rowid_of(a, NULL, off), NULL, "rowid"};
    FromItem from = {.name = table, .alias = alias, .off = off, .schema = schema};
    Select q = {.off = off, .cols = &col, .ncols = 1, .from = &from, .nfrom = 1, .where = ast_copy_expr(a, where, NULL, NULL)};
    RowSink sink = {.begin = found_begin, .row = found_row, .ud = f, .err = err};
    const bool ok = run_select(db, &q, &sink, err, NULL);
    nest_end(db, &n);
    if (f->ids.len > 1) qsort(f->ids.items, f->ids.len, sizeof *f->ids.items, by_id);
    return ok;
}

/* The column of t that cols[i] names; ncols: the rowid; -1: none. */
static int target_of(const Table *t, const char *name) {
    const int c = table_find_column(t, name);
    return c >= 0 ? c : !names_rowid(t, name) ? -1 : t->ipk >= 0 ? t->ipk : t->ncols;
}

/* NEW of an UPDATE: the row with SET's values, generated columns after them. */
static bool updated_row(Db *db, Table *t, const Update *u, const Row *row, TrigRow *nw, DbError *err) {
    Arena *a = &db->stmt_arena;
    Value *v = arena_alloc_raw(a, sizeof(Value) * (size_t)(t->ncols + 1));
    memcpy(v, row->vals, sizeof(Value) * (size_t)t->ncols);
    v[t->ncols] = v_int(row->rowid);
    for (int i = 0; i < u->n; i++) {
        const int c = target_of(t, u->cols[i]);
        if (c < 0) continue; /* (the UPDATE says so) */
        if (c == t->ncols) v[c] = apply_affinity(a, u->exprs[i]->lit, AFF_INTEGER);
        else if (!convert_for_column(a, t, c, u->exprs[i]->lit, &v[c], err, ERR_AT_STATEMENT)) return false;
    }
    Value rowid = t->ipk >= 0 ? v[t->ipk] : v[t->ncols];
    bool gen = false;
    for (int c = 0; c < t->ncols; c++) gen |= t->cols[c].gen_sql != NULL;
    if (gen) {
        SourceList sl;
        Source src;
        Cons cs;
        if (!single_source(db, t->name, 0, ERR_AT_STATEMENT, &sl, &src, err) || !cons_prepare(db, t, &sl, &cs, err)) return false;
        for (int g = 0; g < cs.ngens; g++) {
            const int c = cs.gen_order[g];
            Value x;
            if (!cons_generated(&cs, c, v, rowid.type == VT_INT ? rowid.u.i : 0, &x) || !convert_for_column(a, t, c, x, &v[c], err, ERR_AT_STATEMENT)) return false;
        }
    }
    *nw = row_of(db, t, v, rowid);
    return true;
}

/* SET's values for one row as literals: what is left is UPDATE t SET cols =
 * literals WHERE rowid = the row's. */
static bool set_values(Db *db, Table *t, const Update *u, const Row *row, Update *one, DbError *err) {
    Arena *a = &db->stmt_arena;
    Update *c = ast_copy_update(a, u);
    SourceList sl;
    Source src;
    if (!single_source(db, t->name, 0, u->table_off, &sl, &src, err)) return false;
    if (u->alias) src.name = u->alias;
    EvalCtx ctx;
    eval_ctx_for(&ctx, db, &sl, err);
    ctx.row = row->vals;
    ctx.rowid = row->rowid;
    for (int i = 0; i < u->n; i++) {
        Value v;
        if (!bind_expr(c->exprs[i], &sl, err) || !eval_expr(&ctx, c->exprs[i], &v)) return false;
        Expr *lit = arena_alloc(a, sizeof *lit);
        *lit = (Expr){.kind = EX_LITERAL, .lit = value_copy(a, v), .off = u->exprs[i]->off};
        c->exprs[i] = lit;
    }
    c->where = is_rowid(a, row->rowid, u->table_off);
    c->from = NULL;
    *one = *c;
    return true;
}

/* UPDATE of one row: BEFORE triggers, the change, AFTER triggers. */
static bool update_one(Db *db, const Update *u, const char *name, const TrigSet *s, int64_t rowid, uint32_t off, long long *changes, DbError *err) {
    Table *t = writable(db, name, err);
    if (!t) return false;
    Row *old = row_with_rowid(t, rowid);
    if (!old) return true; /* (a trigger deleted it) */
    row_ref(old);
    const TrigRow was = row_of(db, t, old->vals, v_int(rowid));
    Update one;
    bool skip = false;
    bool ok = set_values(db, t, u, old, &one, err);
    if (ok && s->n[TR_BEFORE]) {
        TrigRow nw;
        ok = updated_row(db, t, &one, old, &nw, err) && fire(db, s, TR_BEFORE, &nw, &was, u->conflict, &skip, err);
        if (ok && !skip) ok = (t = writable(db, name, err)) != NULL;
        skip = skip || (ok && !row_with_rowid(t, rowid));
    }
    if (ok && !skip) {
        Output count;
        out_init(&count, NULL, true);
        ok = update_rows(db, &one, off, &count, err);
        *changes += count.changes;
        const bool done = ok && count.changes > 0;
        const int64_t now = done ? db->stored_rowid : rowid; /* its rowid after the change */
        out_free(&count);
        settle(db);
        ok = ok && fk_actions(db, false, err);
        t = ok && done && s->n[TR_AFTER] ? db_table(db, name) : NULL;
        Row *row = t ? row_with_rowid(t, now) : NULL;
        if (row) {
            row_ref(row);
            const TrigRow nw = row_of(db, t, row->vals, v_int(now));
            ok = fire(db, s, TR_AFTER, &nw, &was, u->conflict, &skip, err);
            row_unref(row);
        }
    }
    row_unref(old);
    return ok;
}

/* UPDATE … FROM: per row (the last of each rowid) SET's values as the join
 * gives them. */
typedef struct FromRows {
    Arena *a;
    int n;
    VEC(Value *) rows; /* rowid, values */
} FromRows;

static bool from_row(RowSink *k, const Value *vals) {
    FromRows *f = k->ud;
    if (vals[0].type != VT_INT) return true;
    Value *v = arena_alloc_raw(f->a, sizeof(Value) * (size_t)(f->n + 1));
    for (int i = 0; i <= f->n; i++) v[i] = value_copy(f->a, vals[i]);
    vec_push(&f->rows, v);
    return true;
}

static int by_first(const void *x, const void *y, void *ud) {
    (void)ud;
    const int64_t a = (*(Value *const *)x)[0].u.i, b = (*(Value *const *)y)[0].u.i;
    return (a > b) - (a < b);
}

static bool from_rows(Db *db, const Update *u, FromRows *f, DbError *err) {
    Arena *a = &db->stmt_arena;
    Update *c = ast_copy_update(a, u);
    Select *q = c->from;
    FromItem *from = arena_alloc(a, sizeof *from * (size_t)(q->nfrom + 2));
    from[0] = (FromItem){.name = u->table, .alias = u->alias, .off = u->table_off, .schema = u->schema};
    memcpy(from + 1, q->from, sizeof *from * (size_t)q->nfrom);
    if (q->nfrom && !from[1].on && from[1].join == JOIN_INNER && !from[1].natural) from[1].join = JOIN_CROSS, from[1].comma = true;
    q->from = from;
    q->nfrom++;
    q->cols = arena_alloc(a, sizeof *q->cols * (size_t)(u->n + 2));
    q->cols[0] = (ResultCol){rowid_of(a, u->alias ? u->alias : u->table, u->table_off), NULL, "rowid"};
    for (int i = 0; i < u->n; i++) q->cols[1 + i] = (ResultCol){c->exprs[i], NULL, u->cols[i]};
    q->ncols = 1 + u->n;
    q->where = c->where;
    *f = (FromRows){.a = a, .n = u->n};
    RowSink sink = {.begin = found_begin, .row = from_row, .ud = f, .err = err};
    return run_select(db, q, &sink, err, NULL);
}

static bool update_from(Db *db, Update *u, const char *name, const TrigSet *s, uint32_t off, long long *changes, DbError *err) {
    FromRows f;
    bool ok = from_rows(db, u, &f, err);
    /* (stable: the last row of a rowid stays the last) */
    if (f.rows.len > 1) sort_with(f.rows.items, f.rows.len, sizeof *f.rows.items, by_first, NULL);
    Update one = *u;
    one.from = NULL;
    one.where = NULL;
    one.exprs = arena_alloc(&db->stmt_arena, sizeof *one.exprs * (size_t)(u->n + 1));
    for (size_t r = 0; r < f.rows.len && ok; r++) {
        const Value *v = f.rows.items[r];
        if (r + 1 < f.rows.len && f.rows.items[r + 1][0].u.i == v[0].u.i) continue;
        Nest n;
        nest_begin(db, &n, true);
        for (int i = 0; i < u->n; i++) {
            one.exprs[i] = arena_alloc(&db->stmt_arena, sizeof(Expr));
            *one.exprs[i] = (Expr){.kind = EX_LITERAL, .lit = v[1 + i], .off = u->exprs[i]->off};
        }
        ok = update_one(db, &one, name, s, v[0].u.i, off, changes, err);
        nest_end(db, &n);
    }
    vec_free(&f.rows);
    return ok;
}

bool trig_update(Db *db, Update *u, const TrigSet *s, uint32_t off, Output *out, DbError *err) {
    long long changes = 0;
    const char *name = u->table;
    start(db);
    if (u->from) {
        const bool done = update_from(db, u, name, s, off, &changes, err);
        return finish(db, done, changes, out, err);
    }
    Found f = {0};
    bool ok = find_rows(db, name, u->alias, u->schema, u->table_off, u->where, &f, err);
    if (ok && !f.ids.len) ok = update_rows(db, u, off, out, err); /* (changes nothing, but looks at the names) */
    for (size_t i = 0; i < f.ids.len && ok; i++) {
        Nest n;
        nest_begin(db, &n, true);
        ok = update_one(db, u, name, s, f.ids.items[i], off, &changes, err);
        nest_end(db, &n);
    }
    vec_free(&f.ids);
    return finish(db, ok, changes, out, err);
}

bool trig_delete(Db *db, Delete *d, const TrigSet *s, Output *out, DbError *err) {
    long long changes = 0;
    const char *name = d->table;
    Found f = {0};
    start(db);
    bool ok = find_rows(db, name, d->alias, d->schema, d->table_off, d->where, &f, err);
    for (size_t i = 0; i < f.ids.len && ok; i++) {
        Nest n;
        nest_begin(db, &n, true);
        Table *t = writable(db, name, err);
        Row *row = t ? row_with_rowid(t, f.ids.items[i]) : NULL;
        ok = t != NULL;
        if (row) {
            row_ref(row);
            const TrigRow was = row_of(db, t, row->vals, v_int(row->rowid));
            bool skip = false;
            ok = fire(db, s, TR_BEFORE, NULL, &was, OC_NONE, &skip, err);
            if (ok && !skip) {
                Delete one = *d;
                one.where = is_rowid(&db->stmt_arena, row->rowid, d->table_off);
                Output count;
                out_init(&count, NULL, true);
                ok = delete_rows(db, &one, &count, err);
                changes += count.changes;
                const bool done = ok && count.changes > 0;
                out_free(&count);
                settle(db);
                ok = ok && fk_actions(db, false, err);
                if (ok && done) ok = fire(db, s, TR_AFTER, NULL, &was, OC_NONE, &skip, err);
            }
            row_unref(row);
        }
        nest_end(db, &n);
    }
    vec_free(&f.ids);
    return finish(db, ok, changes, out, err);
}

/* ---- views ---- */

/* The rows of a query over a view, kept with the names of its columns. */
typedef struct ViewRows {
    Arena *a;
    int n;
    const char **names;
    int *aff, *colls; /* the columns' types and collations */
    VEC(Value *) rows;
} ViewRows;

static bool view_begin(RowSink *k, int ncols, const char *const *names) {
    ViewRows *v = k->ud;
    v->n = ncols;
    v->names = arena_alloc(v->a, sizeof *v->names * (size_t)(ncols + 1));
    v->aff = arena_alloc(v->a, sizeof *v->aff * (size_t)(ncols + 1));
    v->colls = arena_alloc(v->a, sizeof *v->colls * (size_t)(ncols + 1));
    for (int i = 0; i < ncols; i++) {
        v->names[i] = arena_strndup(v->a, names[i], strlen(names[i]));
        v->aff[i] = k->aff && k->aff[i] > 0 ? k->aff[i] : AFF_NONE;
        v->colls[i] = k->colls && k->colls[i] > 0 ? k->colls[i] : 0;
    }
    return true;
}

static bool view_row(RowSink *k, const Value *vals) {
    ViewRows *v = k->ud;
    Value *c = arena_alloc_raw(v->a, sizeof(Value) * (size_t)(v->n + 1));
    for (int i = 0; i < v->n; i++) c[i] = value_copy(v->a, vals[i]);
    vec_push(&v->rows, c);
    return true;
}

/* SELECT v.*, more … FROM v WHERE where [LIMIT 0] */
static bool view_rows(Db *db, const char *view, const char *alias, uint32_t off, Expr *const *more, int nmore, Expr *where, bool none, ViewRows *v, DbError *err) {
    Arena *a = &db->stmt_arena;
    *v = (ViewRows){.a = a};
    Expr *star = arena_alloc(a, sizeof *star), *zero = arena_alloc(a, sizeof *zero);
    *star = (Expr){.kind = EX_STAR, .off = off};
    *zero = (Expr){.kind = EX_LITERAL, .lit = v_int(0), .off = off};
    ResultCol *cols = arena_alloc(a, sizeof *cols * (size_t)(nmore + 2));
    cols[0] = (ResultCol){star, NULL, "*"};
    for (int i = 0; i < nmore; i++) cols[1 + i] = (ResultCol){more[i], NULL, "value"};
    FromItem *from = arena_alloc(a, sizeof *from);
    *from = (FromItem){.name = view, .alias = alias, .off = off};
    Select *q = arena_alloc(a, sizeof *q);
    *q = (Select){.off = off, .cols = cols, .ncols = 1 + nmore, .from = from, .nfrom = 1, .where = where, .limit = none ? zero : NULL};
    RowSink sink = {.begin = view_begin, .row = view_row, .ud = v, .err = err};
    return run_select(db, q, &sink, err, NULL);
}

static int view_column(const ViewRows *v, int n, const char *name) {
    for (int i = 0; i < n; i++) {
        if (same(v->names[i], name)) return i;
    }
    return -1;
}

static bool no_view_column(const char *view, const char *name, uint32_t off, const ViewRows *v, int n, const char *message, DbError *err) {
    if (message) db_error(err, "no_such_column", off, message, view, name);
    else db_error(err, "no_such_column", off, "no such column: %s", name);
    NameHint h;
    name_hint_init(&h, name);
    for (int i = 0; i < n; i++) name_hint_add(&h, v->names[i]);
    name_hint_set(&h, err, "columns");
    return false;
}

typedef struct NewRows {
    Arena *a;
    int n, want;
    uint32_t off;
    const char *view;
    VEC(Value *) rows;
} NewRows;

static bool given_begin(RowSink *k, int ncols, const char *const *names) {
    (void)names;
    NewRows *r = k->ud;
    r->n = ncols;
    if (ncols == r->want) return true;
    db_error(k->err, "syntax_error", r->off, "table %s has %d columns but %d values were supplied", r->view, r->want, ncols);
    db_error_hint(k->err, "expected %d values per row, found %d", r->want, ncols);
    return false;
}

static bool given_row(RowSink *k, const Value *vals) {
    NewRows *r = k->ud;
    Value *c = arena_alloc_raw(r->a, sizeof(Value) * (size_t)(r->n + 1));
    for (int i = 0; i < r->n; i++) c[i] = value_copy(r->a, vals[i]);
    vec_push(&r->rows, c);
    return true;
}

bool trig_no_row(Db *db, const Table *t, TrigRow *r, DbError *err) {
    Arena *a = &db->stmt_arena;
    if (!t->view_sql) {
        Value *none = arena_alloc(a, sizeof *none * (size_t)(t->ncols + 1)); /* (NULLs) */
        *r = row_of(db, t, none, v_null());
        return true;
    }
    ViewRows v;
    if (!view_rows(db, t->name, NULL, 0, NULL, 0, NULL, true, &v, err)) return false;
    *r = (TrigRow){v.n, v.names, arena_alloc(a, sizeof(Value) * (size_t)(v.n + 1)), v.colls, false, v_null(), -1};
    return true;
}

bool trig_view_insert(Db *db, const Insert *ins, const TrigSet *s, uint32_t off, Output *out, DbError *err) {
    Arena *a = &db->stmt_arena;
    ViewRows v;
    if (!view_rows(db, ins->table, NULL, ins->table_off, NULL, 0, NULL, true, &v, err)) return false;
    vec_free(&v.rows);
    int *target = arena_alloc(a, sizeof *target * (size_t)(ins->ncols + v.n + 1));
    for (int i = 0; i < ins->ncols; i++) {
        target[i] = view_column(&v, v.n, ins->cols[i]);
        if (target[i] < 0) return no_view_column(ins->table, ins->cols[i], ins->col_offs[i], &v, v.n, "table %s has no column named %s", err);
    }
    for (int i = 0; i < v.n && !ins->cols; i++) target[i] = i;
    NewRows r = {.a = a, .want = ins->cols ? ins->ncols : v.n, .off = off, .view = ins->table};
    RowSink sink = {.begin = given_begin, .row = given_row, .ud = &r, .err = err};
    bool ok = ins->select ? run_select(db, ins->select, &sink, err, NULL) : given_begin(&sink, ins->row_len, NULL);
    EvalCtx ctx;
    eval_ctx_for(&ctx, db, NULL, err);
    Value *vals = arena_alloc(a, sizeof(Value) * (size_t)(ins->row_len + 1));
    for (int k = 0; k < ins->nrows && ok && !ins->select; k++) {
        for (int i = 0; i < ins->row_len && ok; i++) {
            if (ins->lits && ins->lits[k]) vals[i] = ins->lits[k][i];
            else ok = bind_expr(ins->rows[k][i], NULL, err) && eval_expr(&ctx, ins->rows[k][i], &vals[i]);
        }
        if (ok) given_row(&sink, vals);
    }
    start(db);
    for (size_t k = 0; k < r.rows.len && ok; k++) {
        Value *full = arena_alloc(a, sizeof(Value) * (size_t)(v.n + 1));
        for (int i = 0; i < r.want; i++) full[target[i]] = r.rows.items[k][i];
        const TrigRow nw = {v.n, v.names, full, v.colls, true, v_int(-1), -1};
        bool skip;
        ok = fire(db, s, TR_INSTEAD, &nw, NULL, ins->conflict, &skip, err);
    }
    vec_free(&r.rows);
    return finish(db, ok, 0, out, err);
}

bool trig_view_update(Db *db, Update *u, const TrigSet *s, uint32_t off, Output *out, DbError *err) {
    (void)off;
    Arena *a = &db->stmt_arena;
    if (u->from) return db_error(err, "syntax_error", u->table_off, "UPDATE … FROM on a view is not supported");
    ViewRows v;
    if (!view_rows(db, u->table, u->alias, u->table_off, u->exprs, u->n, u->where, false, &v, err)) return false;
    const int n = v.n - u->n;
    int *target = arena_alloc(a, sizeof *target * (size_t)(u->n + 1));
    bool ok = true;
    for (int i = 0; i < u->n && ok; i++) {
        target[i] = view_column(&v, n, u->cols[i]);
        if (target[i] < 0) ok = no_view_column(u->table, u->cols[i], u->col_offs[i], &v, n, NULL, err);
    }
    start(db);
    for (size_t k = 0; k < v.rows.len && ok; k++) {
        const Value *was = v.rows.items[k];
        Value *now = arena_alloc_raw(a, sizeof(Value) * (size_t)(n + 1));
        memcpy(now, was, sizeof(Value) * (size_t)n);
        for (int i = 0; i < u->n; i++) now[target[i]] = apply_affinity(a, was[n + i], (Affinity)v.aff[target[i]]);
        const TrigRow old = {n, v.names, was, v.colls, false, v_null(), -1}, nw = {n, v.names, now, v.colls, false, v_null(), -1};
        bool skip;
        ok = fire(db, s, TR_INSTEAD, &nw, &old, u->conflict, &skip, err);
    }
    vec_free(&v.rows);
    return finish(db, ok, 0, out, err);
}

bool trig_view_delete(Db *db, Delete *d, const TrigSet *s, Output *out, DbError *err) {
    ViewRows v;
    if (!view_rows(db, d->table, d->alias, d->table_off, NULL, 0, d->where, false, &v, err)) return false;
    bool ok = true;
    start(db);
    for (size_t k = 0; k < v.rows.len && ok; k++) {
        const TrigRow old = {v.n, v.names, v.rows.items[k], v.colls, false, v_null(), -1};
        bool skip;
        ok = fire(db, s, TR_INSTEAD, NULL, &old, OC_NONE, &skip, err);
    }
    vec_free(&v.rows);
    return finish(db, ok, 0, out, err);
}
