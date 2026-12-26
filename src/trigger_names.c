/* What the names in triggers' texts mean. ALTER TABLE: as with views (view_rename.c), RENAME COLUMN and
 * RENAME TO change the names in the texts of all triggers, and DROP COLUMN is
 * refused while one names the column. What a name means is found by binding
 * each statement of a trigger once without rows (Db.dry), with NEW and OLD
 * that are NULL; INSERT, UPDATE and DELETE as queries of what they read.
 * So it is found, too, before a trigger is first used, whether all it names
 * is there. */
#include <stdlib.h>
#include <string.h>

#include "parser.h"
#include "store.h"
#include "temp.h"
#include "trigger.h"

typedef struct Probe {
    Db *db;
    NameProbe *p;
    DbError *err;
    bool strict; /* the columns that are written are looked up, the values counted */
    bool temp;   /* a TEMP trigger: it may name TEMP tables */
} Probe;

static bool count_columns(RowSink *k, int ncols, const char *const *names) {
    (void)names;
    *(int *)k->ud = ncols;
    return true;
}

static bool no_row(RowSink *k, const Value *vals) {
    (void)k, (void)vals;
    return true;
}

/* The names in a query; *ncols: how many columns it gives. */
static bool query(const Probe *x, Select *q, int *ncols) {
    RowSink sink = {.begin = count_columns, .row = no_row, .ud = ncols, .err = x->err};
    x->db->dry++;
    const bool ok = run_select(x->db, q, &sink, x->err, NULL);
    x->db->dry--;
    return ok;
}

/* … in n expressions and WHERE over a table (NULL: none), and UPDATE's FROM. */
static bool reads(const Probe *x, Expr **e, int n, const char *table, const char *alias, uint32_t off, const Select *more, Expr *where) {
    Arena *a = &x->db->stmt_arena;
    Expr *one = arena_alloc(a, sizeof *one);
    *one = (Expr){.kind = EX_LITERAL, .lit = v_int(1), .off = off};
    ResultCol *cols = arena_alloc(a, sizeof *cols * (size_t)(n + 1));
    cols[0] = (ResultCol){one, NULL, "1"};
    for (int i = 0; i < n; i++) cols[i] = (ResultCol){e[i], NULL, "value"};
    const int extra = more ? more->nfrom : 0;
    FromItem *from = arena_alloc(a, sizeof *from * (size_t)(extra + 2));
    from[0] = (FromItem){.name = table, .alias = alias, .off = off};
    if (extra) memcpy(from + 1, more->from, sizeof *from * (size_t)extra);
    if (extra && !from[1].on && from[1].join == JOIN_INNER && !from[1].natural) from[1].join = JOIN_CROSS;
    Select *q = arena_alloc(a, sizeof *q);
    *q = (Select){.off = off, .cols = cols, .ncols = n ? n : 1, .from = from, .nfrom = table ? 1 + extra : 0, .where = where};
    int ncols;
    return query(x, q, &ncols);
}

/* The table that a statement changes, and the columns it writes there (for
 * ALTER TABLE one that is not there is no error, as in SQLite). */
typedef enum { T_INSERT, T_SET, T_CONFLICT /* (it only names them) */ } Target;
static bool target(const Probe *x, const char *table, uint32_t off, const char **cols, const uint32_t *offs, int n, Target how) {
    Table *t = table_def_in(x->db, table, x->temp ? 0 : 'm');
    if (!t) return table_not_there(x->db, x->temp ? 0 : 's', table, off, x->err);
    if (t == x->p->t && x->p->col < 0) vec_push(&x->p->places, off | PLACE_FROM);
    for (int i = 0; i < n && !t->view_sql; i++) {
        const int c = table_find_column(t, cols[i]);
        if (x->strict && c < 0 && !names_rowid(t, cols[i]) && !t->fts) {
            return how == T_INSERT ? db_error(x->err, "no_such_column", offs[i], "table %s has no column named %s", table, cols[i])
                           : db_error(x->err, "no_such_column", offs[i], "no such column: %s", cols[i]);
        }
        if (x->strict && c >= 0 && t->cols[c].gen_sql && how != T_CONFLICT) return generated_write_error(t, c, offs[i], x->err);
        if (c >= 0 && t == x->p->t && c == x->p->col && !x->p->read) vec_push(&x->p->places, offs[i]);
    }
    return true;
}

/* As many values as columns? */
static bool counts(const Probe *x, const Insert *ins, int nvals) {
    const Table *t = table_def_in(x->db, ins->table, 0);
    if (!x->strict || t->view_sql || t->fts || !nvals) return true;
    int want = ins->cols ? ins->ncols : 0;
    for (int c = 0; c < t->ncols && !ins->cols; c++) want += !t->cols[c].gen_sql;
    if (nvals == want) return true;
    return ins->cols ? db_error(x->err, "syntax_error", ins->table_off, "%d values for %d columns", nvals, want)
                     : db_error(x->err, "syntax_error", ins->table_off, "table %s has %d columns but %d values were supplied", t->name, want, nvals);
}

static bool insert(const Probe *x, Insert *ins) {
    if (!target(x, ins->table, ins->table_off, ins->cols, ins->col_offs, ins->cols ? ins->ncols : 0, T_INSERT)) return false;
    int nvals = ins->row_len;
    if (ins->select && !query(x, ins->select, &nvals)) return false;
    if (!counts(x, ins, nvals)) return false;
    for (int r = 0; !ins->select && r < ins->nrows; r++) {
        if (ins->rows && ins->rows[r] && !reads(x, ins->rows[r], ins->row_len, NULL, NULL, ins->table_off, NULL, NULL)) return false;
    }
    for (int i = 0; i < ins->nups; i++) {
        const Upsert *u = &ins->ups[i];
        if (!target(x, ins->table, ins->table_off, u->target, u->target_offs, u->ntarget, T_CONFLICT) ||
            !target(x, ins->table, ins->table_off, u->cols, u->col_offs, u->do_update ? u->n : 0, T_SET) ||
            !upsert_names(x->db, table_def_in(x->db, ins->table, 0), u, x->err)) {
            return false;
        }
    }
    return true;
}

static bool statement(const Probe *x, Stmt *st) {
    int ncols;
    ctes_push(x->db, st->ctes, st->nctes, NULL);
    switch (st->kind) {
    case ST_SELECT: return query(x, st->select, &ncols);
    case ST_INSERT: return insert(x, st->insert);
    case ST_UPDATE: {
        Update *u = st->update;
        return target(x, u->table, u->table_off, u->cols, u->col_offs, u->n, T_SET) && reads(x, u->exprs, u->n, u->table, u->alias, u->table_off, u->from, u->where);
    }
    default: {
        Delete *d = st->del;
        return target(x, d->table, d->table_off, NULL, NULL, 0, T_SET) && reads(x, NULL, 0, d->table, d->alias, d->table_off, NULL, d->where);
    }
    }
}

/* The places in the text of trigger tr on table of (p->places); false if it
 * does not bind. temp: a TEMP one. when: goes into the error (NULL: before the trigger is
 * used, the error alone). */
static bool probe_trigger(Db *db, const Table *of, bool temp, const Trigger *tr, NameProbe *p, const char *when, DbError *err) {
    DbError inner = {0};
    if (!trig_enter(db, err)) return false;
    Nest outer;
    nest_begin(db, &outer, false);
    Arena *a = &db->stmt_arena; /* (of the names: the statements have others) */
    const Stmt *st = parse_kept(a, tr->sql, temp, &inner);
    bool ok = st && st->kind == ST_CREATE_TRIGGER;
    if (ok) {
        const TriggerDef *d = st->trigger;
        const Probe x = {db, p, &inner, !when, temp};
        TrigRow none;
        ok = trig_no_row(db, of, &none, &inner);
        const TrigRow *nw = d->event == ST_DELETE ? NULL : &none, *old = d->event == ST_INSERT ? NULL : &none;
        p->rows = of == p->t;
        if (p->rows && p->col < 0) vec_push(&p->places, d->table_off | PLACE_FROM);
        for (int i = 0; p->rows && p->col >= 0 && !p->read && i < d->ncols; i++) {
            if (table_find_column(of, d->cols[i]) == p->col) vec_push(&p->places, d->col_offs[i]);
        }
        name_probe = p;
        for (int i = d->when ? -1 : 0; i < d->nbody && ok; i++) {
            Nest n;
            nest_begin(db, &n, false);
            if (i < 0) {
                Expr *when = ast_copy_expr(&db->stmt_arena, d->when, nw, old);
                ok = reads(&x, &when, 1, NULL, NULL, d->table_off, NULL, NULL);
            } else {
                ok = statement(&x, ast_copy(&db->stmt_arena, d->body[i], nw, old));
            }
            nest_end(db, &n);
        }
        name_probe = NULL;
    }
    nest_end(db, &outer);
    trig_leave(db);
    if (!ok && !when) {
        const bool table = !temp && strncmp(inner.message, "no such table: ", 15) == 0 && strncmp(inner.message + 15, "main.", 5) != 0;
        db_error(err, inner.code, ERR_AT_STATEMENT, "%s%s", table ? "no such table: main." : "", inner.message + (table ? 15 : 0));
        db_error_hint(err, "in trigger %s of %s%s%s", tr->name, of->name, *inner.hint ? ": " : "", inner.hint);
    } else if (!ok) {
        const bool table = !temp && strncmp(inner.message, "no such table: ", 15) == 0 && strncmp(inner.message + 15, "main.", 5) != 0;
        db_error(err, "syntax_error", ERR_AT_STATEMENT, "error in trigger %s%s: %s%s", tr->name, when, table ? "no such table: main." : "", inner.message + (table ? 15 : 0));
        db_error_hint(err, "DROP TRIGGER %s, or make what it names again, before you change the tables", tr->name);
    }
    return ok;
}

typedef struct Ref {
    const Table *of; /* the table it is kept by … */
    size_t at;       /* … in of->triggers */
    const Table *on; /* the table it is on */
} Ref;
typedef VEC(Ref) Refs;

static const Trigger *trigger_of(const Ref *r) { return &r->of->triggers.items[r->at]; }

static int by_seq(const void *a, const void *b) {
    const uint64_t x = trigger_of(a)->seq, y = trigger_of(b)->seq;
    return (x > y) - (x < y);
}

/* Every trigger, the oldest first (but TEMP ones on a table that another
 * session dropped). */
static Refs all_triggers(Db *db) {
    Refs v = {0};
    size_t it = 0;
    const HmEntry *e;
    while (hm_next(&db->catalog.tables, &it, &e)) {
        Table *t = e->value;
        for (size_t k = 0; k < t->triggers.len; k++) {
            const char *on = t->triggers.items[k].on;
            const Table *x = on ? table_def_in(db, on, 0) : t;
            if (x) vec_push(&v, ((Ref){t, k, x}));
        }
    }
    if (v.len > 1) qsort(v.items, v.len, sizeof *v.items, by_seq);
    return v;
}

bool triggers_rename(Db *db, const Table *t, int col, const NewName *to, DbError *err) {
    typedef struct Fresh {
        char *name, *sql;
        size_t at;
        bool on; /* the table it is on changes its name */
    } Fresh;
    VEC(Fresh) fresh = {0};
    Refs all = all_triggers(db);
    bool ok = true;
    for (size_t i = 0; i < all.len && ok; i++) {
        const Ref *r = &all.items[i];
        NameProbe p = {.t = t, .col = col};
        ok = probe_trigger(db, r->on, r->of->temp, trigger_of(r), &p, "", err);
        const bool on = col < 0 && r->on == t && r->on != r->of;
        if (ok && p.places.len) vec_push(&fresh, ((Fresh){xstrndup(r->of->name, strlen(r->of->name)), names_replaced(trigger_of(r)->sql, &p, to), r->at, on}));
        vec_free(&p.places);
    }
    vec_free(&all);
    for (size_t i = 0; i < fresh.len; i++) {
        Fresh *f = &fresh.items[i];
        if (ok) {
            Table *w = table_for_def(db, catalog_find(&db->catalog, f->name));
            Trigger *x = &w->triggers.items[f->at];
            free(x->sql);
            x->sql = f->sql;
            if (f->on) free(x->on), x->on = xstrndup(to->s, strlen(to->s));
            table_touch(w);
        } else {
            free(f->sql);
        }
        free(f->name);
    }
    vec_free(&fresh);
    return ok;
}

bool triggers_drop_ok(Db *db, const Table *t, int col, uint32_t off, DbError *err) {
    Refs all = all_triggers(db);
    bool ok = true;
    for (size_t i = 0; i < all.len && ok; i++) {
        const Trigger *tr = trigger_of(&all.items[i]);
        NameProbe p = {.t = t, .col = col, .read = true};
        ok = probe_trigger(db, all.items[i].on, all.items[i].of->temp, tr, &p, "", err);
        if (ok && p.places.len) {
            ok = db_error(err, "syntax_error", off, "error in trigger %s after drop column: no such column: %s", tr->name, name_written(&db->stmt_arena, tr->sql, &p));
            db_error_hint(err, "DROP TRIGGER %s first: it names %s.%s", tr->name, t->name, t->cols[col].name);
        }
        vec_free(&p.places);
    }
    vec_free(&all);
    return ok;
}

bool triggers_exist(Db *db) {
    Refs all = all_triggers(db);
    const bool any = all.len > 0;
    vec_free(&all);
    return any;
}

bool triggers_bind(Db *db, const char *when, DbError *err) {
    Refs all = all_triggers(db);
    bool ok = true;
    for (size_t i = 0; i < all.len && ok; i++) {
        NameProbe none = {0};
        ok = probe_trigger(db, all.items[i].on, all.items[i].of->temp, trigger_of(&all.items[i]), &none, when, err);
    }
    vec_free(&all);
    return ok;
}

bool trigger_names_ok(Db *db, const Table *of, bool temp, const Trigger *tr, DbError *err) {
    NameProbe none = {0};
    NameProbe *was = name_probe;
    const bool ok = probe_trigger(db, of, temp, tr, &none, NULL, err);
    name_probe = was;
    return ok;
}
