/* PRAGMA statements and the settings of the run (pragma.h). */
#include "pragma.h"

#include "exec_int.h"
#include "fkey.h"
#include "hub.h"
#include "parser.h"
#include "store.h"
#include "strbuf.h"
#include "util.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* (per thread: each connection of the server is a session of its own) */
static _Thread_local double recall_target = -1; /* < 0: not read from the environment yet */

/* A recall target from a number or a text ('exact', '0.9'); false if it
 * is none (outside [0.5, 1], NULL, other text). */
static bool recall_from_value(Value v, double *r) {
    double x;
    if (v.type == VT_INT) {
        x = (double)v.u.i;
    } else if (v.type == VT_REAL) {
        x = v.u.r;
    } else if (v.type == VT_TEXT) {
        char buf[64];
        size_t n = v.n < sizeof buf - 1 ? v.n : sizeof buf - 1;
        memcpy(buf, v.u.s, n);
        buf[n] = 0;
        if (ascii_casecmp_n(buf, n, "exact", 5) == 0) {
            *r = 1;
            return true;
        }
        char *end;
        x = strtod(buf, &end);
        while (*end == ' ') end++;
        if (end == buf || *end || n != v.n) return false;
    } else {
        return false;
    }
    if (!(x >= 0.5 && x <= 1.0)) return false;
    *r = x;
    return true;
}

double vector_recall(void) {
    if (recall_target < 0) {
        recall_target = 0.95;
        const char *env = getenv("MINIDB_VECTOR_RECALL");
        if (env && *env) {
            double r;
            if (recall_from_value(v_text(env, (uint32_t)strlen(env)), &r)) {
                recall_target = r;
            } else {
                fprintf(stderr, "minidb: MINIDB_VECTOR_RECALL=%s is not a recall target between 0.5 and 1 or "
                                "'exact'; using 0.95\n", env);
            }
        }
    }
    return recall_target;
}

void vector_recall_set(double r) {
    recall_target = r;
}

const char *vector_recall_text(char *buf, int len) {
    double r = vector_recall();
    if (r >= 1) snprintf(buf, (size_t)len, "1 (exact)");
    else snprintf(buf, (size_t)len, "%.15g", r);
    return buf;
}

bool pragma_is_check(const PragmaStmt *pr) {
    const size_t n = strlen(pr->name);
    return ascii_casecmp_n(pr->name, n, "integrity_check", 15) == 0 || ascii_casecmp_n(pr->name, n, "quick_check", 11) == 0;
}

bool pragma_reads(const PragmaStmt *pr) { return pragma_is_check(pr) || pragma_stored(pr) || pragma_list_kind(pr->name, strlen(pr->name)) >= 0; }

/* As SQLite's: one row "ok", or a row per problem. */
static bool integrity_check(Db *db, const char *name, Output *out) {
    const char *const names[] = {name};
    StrBuf sb;
    sb_init(&sb);
    if (!db->hub) {
        store_check(db, &sb, 100);
    } else if (hub_check_begin(db)) {
        store_check(db, &sb, 100);
        hub_check_end(db);
    }
    size_t it = 0;
    const HmEntry *e;
    while (hm_next(&db->catalog.tables, &it, &e)) { /* the rows can be read */
        const Table *t = e->value;
        Table *rows = db_table(db, t->name);
        if (!rows) sb_printf(&sb, "table %s: its rows are damaged\n", t->name);
        else if (!rows->view_sql && !rows->fts) integrity_of_rows(db, rows, &sb);
    }
    out_begin_rows(out, 1, names);
    if (!sb.len) sb_puts(&sb, "ok\n");
    for (const char *p = sb.buf, *nl; (nl = strchr(p, '\n')) != NULL; p = nl + 1) {
        Value v = v_text(p, (uint32_t)(nl - p));
        out_row(out, &v);
    }
    out_end_rows(out);
    sb_free(&sb);
    db->load_failed = false; /* (reported; later statements find out again) */
    return true;
}

static void emit_out(void *ud, const Value *row) { out_row(ud, row); }

/* PRAGMA table_info(t) and the other listings (pragma_list_kind) as
 * SQLite: no rows for an unknown name. */
static bool listing(Db *db, const PragmaStmt *pr, int kind, Output *out, DbError *err) {
    int ncols;
    const char *const *names = pragma_list_cols(kind, &ncols);
    const char *name = NULL;
    if (pr->has_value && pr->is_name) {
        name = pr->name_value;
    } else if (pr->has_value) {
        EvalCtx ctx = {.arena = &db->stmt_arena, .err = err};
        Value v;
        if (!bind_expr(pr->value, NULL, err) || !eval_expr(&ctx, pr->value, &v)) return false;
        if (v.type == VT_TEXT) name = arena_strndup(&db->stmt_arena, v.u.s, v.n);
    }
    out_begin_rows(out, ncols, names);
    if (!pragma_list_rows(db, kind, name, emit_out, out, err)) return false;
    out_end_rows(out);
    return true;
}

static bool one_value(Output *out, const char *name, Value v) {
    const char *const names[] = {name};
    out_begin_rows(out, 1, names);
    out_row(out, &v);
    out_end_rows(out);
    return true;
}

/* ON, OFF, yes, no, true, false or a number, as SQLite takes them (others: false). */
static bool switch_value(Db *db, const PragmaStmt *pr, bool *on, DbError *err) {
    Value v;
    if (pr->is_name) {
        v = v_text(pr->name_value, (uint32_t)strlen(pr->name_value));
    } else {
        EvalCtx ctx = {.arena = &db->stmt_arena, .err = err};
        if (!bind_expr(pr->value, NULL, err) || !eval_expr(&ctx, pr->value, &v)) return false;
    }
    static const char *const yes[] = {"on", "yes", "true"};
    *on = v.type == VT_INT && v.u.i != 0;
    if (v.type == VT_REAL) *on = (int64_t)v.u.r != 0;
    for (size_t i = 0; v.type == VT_TEXT && i < sizeof yes / sizeof *yes; i++) *on |= ascii_casecmp_n(v.u.s, v.n, yes[i], strlen(yes[i])) == 0;
    if (v.type == VT_TEXT && v.n && v.u.s[0] >= '0' && v.u.s[0] <= '9') *on = strtol(arena_strndup(&db->stmt_arena, v.u.s, v.n), NULL, 10) != 0;
    return true;
}

/* PRAGMA foreign_keys (not within a transaction), defer_foreign_keys. */
static bool foreign_keys(Db *db, const PragmaStmt *pr, bool defer, Output *out, DbError *err) {
    if (!pr->has_value) return one_value(out, defer ? "defer_foreign_keys" : "foreign_keys", v_int(defer ? fk_deferring(db) : fk_on(db)));
    bool on;
    if (!switch_value(db, pr, &on, err)) return false;
    if (defer) fk_defer(db, on);
    else if (!db->in_txn) fk_set(db, on);
    out_changes(out, 0);
    return true;
}

bool exec_pragma(Db *db, const PragmaStmt *pr, Output *out, DbError *err) {
    size_t nl = strlen(pr->name);
    if (pragma_is_check(pr)) return integrity_check(db, nl == 11 ? "quick_check" : "integrity_check", out);
    int kind = pragma_list_kind(pr->name, nl);
    if (kind >= 0) return listing(db, pr, kind, out, err);
    if (!pr->has_value && ascii_casecmp_n(pr->name, nl, "encoding", 8) == 0) return one_value(out, "encoding", v_text("UTF-8", 5));
    const bool defer = ascii_casecmp_n(pr->name, nl, "defer_foreign_keys", 18) == 0;
    if (defer || ascii_casecmp_n(pr->name, nl, "foreign_keys", 12) == 0) return foreign_keys(db, pr, defer, out, err);
    bool known;
    if (!pragma_setting(db, pr, out, err, &known)) return false;
    if (known) return true;
    if (ascii_casecmp_n(pr->name, nl, "vector_recall", 13) != 0) {
        out_changes(out, 0); /* as SQLite: an unknown pragma does nothing */
        return true;
    }
    if (!pr->has_value) {
        const double r = vector_recall();
        return one_value(out, "vector_recall", r >= 1 ? v_int(1) : v_real(r));
    }
    Value v;
    if (pr->is_name) {
        v = v_text(pr->name_value, (uint32_t)strlen(pr->name_value));
    } else {
        EvalCtx ctx = {.arena = &db->stmt_arena, .err = err};
        if (!bind_expr(pr->value, NULL, err) || !eval_expr(&ctx, pr->value, &v)) return false;
    }
    double r;
    if (!recall_from_value(v, &r)) {
        db_error(err, "syntax_error", pr->value_off, "invalid value for PRAGMA vector_recall");
        db_error_hint(err, "expected a recall target between 0.5 and 1 or 'exact' (1 = exact search)");
        return false;
    }
    vector_recall_set(r);
    out_changes(out, 0);
    return true;
}

/* Whether the '(' at s[0] is closed by the ')' at s[n - 1] (strings and
 * quoted names skipped). */
static bool encloses(const char *s, size_t n) {
    int depth = 0;
    for (size_t i = 0; i < n; i++) {
        const char c = s[i];
        if (c == '\'' || c == '"' || c == '`' || c == '[') {
            const char close = c == '[' ? ']' : c;
            for (i++; i < n && s[i] != close; i++) {}
            continue;
        }
        if (c == '(') depth++;
        else if (c == ')' && --depth == 0) return i == n - 1;
    }
    return false;
}

/* A view's columns: its query run until its first row would come. */
typedef struct ViewCols {
    void (*emit)(void *ud, const Value *row);
    void *ud;
    const Table *view;
} ViewCols;

/* A view column's type as SQLite gives it (sqlite3SubqueryColumnTypes):
 * the declared type of the column it shows if that has the expression's
 * affinity, else the affinity's own name (none: ""). */
static const char *view_col_type(const char *decl, int aff) {
    if (decl && *decl && aff >= 0 && (int)affinity_of_type(decl) == aff) return decl;
    switch (aff) {
    case AFF_NONE: return "BLOB";
    case AFF_TEXT: return "TEXT";
    case AFF_NUMERIC: return "NUM";
    case AFF_INTEGER: return "INT";
    case AFF_REAL: return "REAL";
    default: return "";
    }
}

static bool view_cols_begin(RowSink *k, int ncols, const char *const *names) {
    ViewCols *vc = k->ud;
    for (int i = 0; i < ncols; i++) {
        const char *name = vc->view->ncols == ncols ? vc->view->cols[i].name : names[i];
        const char *type = k->types ? k->types[i] : view_col_type(k->decl ? k->decl[i] : "", k->aff ? k->aff[i] : -1);
        Value row[7] = {v_int(i), v_text(name, (uint32_t)strlen(name)), v_text(type, (uint32_t)strlen(type)), v_int(0),
                        v_null(), v_int(0), v_int(0)};
        vc->emit(vc->ud, row);
    }
    return true;
}

static bool view_cols_row(RowSink *k, const Value *vals) {
    (void)k, (void)vals;
    return false; /* (no rows needed) */
}

bool pragma_table_info_rows(Db *db, const char *name, bool xinfo, void (*emit)(void *ud, const Value *row), void *ud,
                            DbError *err) {
    Table *t = name ? catalog_find(&db->catalog, name) : NULL;
    if (t && t->view_sql) {
        DbError perr = {0};
        Stmt *st = parse_statement(&db->stmt_arena, t->view_sql, strlen(t->view_sql), &perr);
        ViewCols vc = {emit, ud, t};
        RowSink sink = {.begin = view_cols_begin, .row = view_cols_row, .ud = &vc, .err = err};
        if (!st || st->kind != ST_CREATE_VIEW || (!run_select(db, st->view->select, &sink, err, NULL) && err->set)) return false;
        t = NULL;
    }
    for (int i = 0, cid = 0; t && i < t->ncols; i++) {
        const Column *c = &t->cols[i];
        if (c->gen_sql && !xinfo) continue;
        int pk = i == t->ipk;
        for (size_t k = 0; k < t->keys.len && !pk; k++) {
            const TableKey *key = &t->keys.items[k];
            for (int j = 0; key->primary && j < key->n; j++) {
                if (key->cols[j] == i) pk = j + 1;
            }
        }
        const char *type = c->decl_type ? c->decl_type : "";
        Value dflt = v_null();
        if (c->default_sql) { /* (SQLite: DEFAULT (expr) shows expr) */
            size_t n = strlen(c->default_sql), off = 0;
            if (n >= 2 && c->default_sql[0] == '(' && c->default_sql[n - 1] == ')' && encloses(c->default_sql, n)) off = 1;
            dflt = v_text(c->default_sql + off, (uint32_t)(n - 2 * off));
        }
        /* (table_xinfo: hidden 2 = a VIRTUAL generated column, 3 = STORED) */
        Value row[7] = {v_int(cid++), v_text(c->name, (uint32_t)strlen(c->name)), v_text(type, (uint32_t)strlen(type)),
                        v_int(c->not_null), dflt, v_int(pk), v_int(c->gen_sql ? 2 + c->gen_stored : 0)};
        emit(ud, row);
    }
    return true;
}
