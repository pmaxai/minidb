/* The commands of fts5 tables, INSERT INTO docs(docs) VALUES ('optimize'):
 * the posting index always matches the table here, so those for its upkeep
 * have nothing to do beyond checking what was asked for. The others are for
 * tables with external content (FtsTable.content), whose rows are copies:
 * 'rebuild' takes them from the content table again, 'delete' (with the
 * rowid and the old text, as triggers give them) and 'delete-all' remove
 * them. */
#include "dml.h"

#include <string.h>

#include "cold_write.h"
#include "eval.h"
#include "fts.h"
#include "store.h"
#include "parser.h"
#include "util.h"

static bool same_name(const char *a, const char *b) { return ascii_casecmp_n(a, strlen(a), b, strlen(b)) == 0; }

/* Commands with a number as `rank`, and the numbers SQLite takes. */
static const struct {
    const char *name;
    bool number;
    int64_t min, max;
} commands[] = {
    {"optimize", false, 0, 0},       {"rebuild", false, 0, 0},
    {"integrity-check", false, 0, 0}, {"flush", false, 0, 0},
    {"merge", false, 0, 0},          {"automerge", true, 0, 64},
    {"usermerge", true, 2, 16},      {"crisismerge", true, 0, INT32_MAX},
    {"deletemerge", true, 0, INT32_MAX}, {"pgsz", true, 32, 64 * 1024},
    {"hashsize", true, 1, INT32_MAX}, {"secure-delete", true, 0, INT32_MAX},
    {"delete", false, 0, 0},         {"delete-all", false, 0, 0},
};

bool is_fts_command(const Table *t, const Insert *ins) {
    if (!t->fts || !ins->cols || ins->nups) return false;
    bool named = false;
    for (int i = 0; i < ins->ncols; i++) {
        const bool own = table_find_column(t, ins->cols[i]) >= 0 || is_rowid_name(ins->cols[i]); /* (for 'delete') */
        const bool self = !own && same_name(ins->cols[i], t->name);
        if (!own && !self && !same_name(ins->cols[i], "rank")) return false;
        named |= self;
    }
    return named;
}

/* One statement of this file's own; in a transaction, on a table that may
 * not be read yet. */
static bool run_stmt(Db *db, Stmt *st, DbError *err) {
    Output none;
    out_init(&none, NULL, true);
    Table *cold = db->in_txn ? cold_write_begin(db, st, true) : NULL;
    const bool ok = st->kind == ST_DELETE ? exec_delete(db, st->del, &none, err) : exec_insert(db, st, &none, err);
    if (table_sort_pending()) db_sort_tables(db);
    if (cold) cold_write_done(db, cold, ok);
    out_free(&none);
    return ok;
}

static bool run(Db *db, const char *sql, uint32_t off, DbError *err) {
    const char *text = arena_strndup(&db->stmt_arena, sql, strlen(sql));
    Stmt *st = parse_statement(&db->stmt_arena, text, strlen(text), err);
    const bool ok = st && run_stmt(db, st, err);
    if (!ok) err->off = off;
    return ok;
}

static void quoted(StrBuf *sb, const char *name) {
    sb_putc(sb, '"');
    for (const char *p = name; *p; p++) {
        if (*p == '"') sb_putc(sb, '"');
        sb_putc(sb, *p);
    }
    sb_putc(sb, '"');
}

/* DELETE FROM t; INSERT INTO t(rowid, cols …) SELECT content_rowid, cols …
 * FROM content. */
static bool rebuild(Db *db, const Table *t, uint32_t off, DbError *err) {
    const FtsTable *f = t->fts;
    if (!f->content) return true;
    if (!*f->content) {
        db_error(err, "syntax_error", off, "'rebuild' may not be used with a contentless fts5 table");
        db_error_hint(err, "a table with content = '' has no text to read again: expected INSERT INTO %s(rowid, …) with the text", t->name);
        return false;
    }
    StrBuf all = {0}, fill = {0};
    sb_puts(&all, "DELETE FROM ");
    quoted(&all, t->name);
    sb_puts(&fill, "INSERT INTO ");
    quoted(&fill, t->name);
    sb_puts(&fill, "(rowid");
    for (int c = 0; c < t->ncols; c++) sb_puts(&fill, ", "), quoted(&fill, t->cols[c].name);
    sb_puts(&fill, ") SELECT T.");
    quoted(&fill, f->content_rowid ? f->content_rowid : "rowid");
    for (int c = 0; c < t->ncols; c++) sb_puts(&fill, ", T."), quoted(&fill, t->cols[c].name);
    sb_puts(&fill, " FROM ");
    quoted(&fill, f->content);
    sb_puts(&fill, " AS T");
    txn_stmt_begin(db);
    const bool ok = run(db, sb_cstr(&all), off, err) && run(db, sb_cstr(&fill), off, err);
    txn_stmt_end(db, ok);
    sb_free(&all);
    sb_free(&fill);
    return ok;
}

bool fts_rebuild(Db *db, const char *name, DbError *err) {
    const Table *t = db_table(db, name);
    return t && t->fts && rebuild(db, t, ERR_AT_STATEMENT, err);
}

bool fts_set_rank(Db *db, const Table *t, Value rank, uint32_t off, DbError *err) {
    const char *text = rank.type == VT_TEXT ? arena_strndup(&db->stmt_arena, rank.u.s, rank.n) : "";
    FtsTable *now = fts_table_clone(t->fts);
    const bool ok = fts_table_rank(now, text);
    fts_table_free(now);
    if (!ok) {
        db_error(err, "syntax_error", off, "invalid rank function for fts5 table %s: %s", t->name, text);
        db_error_hint(err, "expected INSERT INTO %s(%s, rank) VALUES ('rank', 'bm25(10.0, 5.0)'): bm25 with a weight per column", t->name, t->name);
        return false;
    }
    Table *w = table_for_write(db, db_table(db, t->name));
    return fts_table_rank(w->fts, text);
}

/* 'delete' and 'delete-all' (rowid: the former's). */
static bool remove_rows(Db *db, const Table *t, bool all, Value rowid, uint32_t off, DbError *err) {
    if (!t->fts->content) {
        const char *what = all ? "delete-all" : "delete";
        db_error(err, "syntax_error", off, "'%s' may only be used with a contentless or external content fts5 table", what);
        db_error_hint(err, "%s has its own text: expected DELETE FROM %s%s", t->name, t->name, all ? "" : " WHERE rowid = …");
        return false;
    }
    StrBuf sb = {0};
    sb_puts(&sb, "DELETE FROM ");
    quoted(&sb, t->name);
    if (!all) sb_printf(&sb, " WHERE rowid = %lld", (long long)(rowid.type == VT_INT ? rowid.u.i : 0));
    const bool ok = (!all && rowid.type != VT_INT) || run(db, sb_cstr(&sb), off, err);
    sb_free(&sb);
    return ok;
}

static bool run_command(Db *db, const Table *t, Value name, Value arg, Value rowid, uint32_t off, DbError *err) {
    char cmd[32];
    snprintf(cmd, sizeof cmd, "%.*s", name.type == VT_TEXT ? (int)name.n : 0, name.type == VT_TEXT ? name.u.s : "");
    if (same_name(cmd, "rank")) return fts_set_rank(db, t, arg, off, err);
    for (size_t i = 0; i < sizeof commands / sizeof *commands; i++) {
        if (!same_name(cmd, commands[i].name)) continue;
        if (same_name(cmd, "rebuild")) return rebuild(db, t, off, err);
        if (same_name(cmd, "delete") || same_name(cmd, "delete-all")) return remove_rows(db, t, !same_name(cmd, "delete"), rowid, off, err);
        if (!commands[i].number) return true;
        if (arg.type == VT_INT && arg.u.i >= commands[i].min && arg.u.i <= commands[i].max) return true;
        db_error(err, "syntax_error", off, "invalid value for the fts5 command '%s'", commands[i].name);
        db_error_hint(err, "expected INSERT INTO %s(%s, rank) VALUES ('%s', n) with n from %lld to %lld", t->name, t->name,
                      commands[i].name, (long long)commands[i].min, (long long)commands[i].max);
        return false;
    }
    db_error(err, "syntax_error", off, "unknown fts5 command: '%s'", cmd);
    StrBuf names = {0};
    for (size_t i = 0; i < sizeof commands / sizeof *commands; i++) {
        sb_printf(&names, "%s%s", i ? ", " : "", commands[i].name);
    }
    db_error_hint(err, "expected one of %s", sb_cstr(&names));
    sb_free(&names);
    return false;
}

/* The rows of an INSERT that has a column for commands. */
typedef struct Given {
    Arena *a;
    int n; /* values in each */
    VEC(Value *) rows;
} Given;

static bool given_begin(RowSink *k, int ncols, const char *const *names) {
    (void)names;
    ((Given *)k->ud)->n = ncols;
    return true;
}

static bool given_row(RowSink *k, const Value *vals) {
    Given *g = k->ud;
    Value *v = arena_alloc(g->a, sizeof *v * (size_t)(g->n + 1));
    for (int i = 0; i < g->n; i++) v[i] = value_copy(g->a, vals[i]);
    vec_push(&g->rows, v);
    return true;
}

static bool given_rows(Db *db, const Insert *ins, Given *g, DbError *err) {
    *g = (Given){.a = &db->stmt_arena, .n = ins->row_len};
    if (ins->select) {
        RowSink sink = {.begin = given_begin, .row = given_row, .ud = g, .err = err};
        return run_select(db, ins->select, &sink, err, NULL);
    }
    EvalCtx ctx;
    eval_ctx_for(&ctx, db, NULL, err);
    for (int r = 0; r < ins->nrows; r++) {
        Value *v = arena_alloc(g->a, sizeof *v * (size_t)(g->n + 1));
        for (int i = 0; i < g->n; i++) {
            if (ins->lits && ins->lits[r]) v[i] = ins->lits[r][i];
            else if (!bind_expr(ins->rows[r][i], NULL, err) || !eval_expr(&ctx, ins->rows[r][i], &v[i])) return false;
        }
        vec_push(&g->rows, v);
    }
    return true;
}

/* A row without a command is one like any other: INSERT INTO t(its other columns). */
static bool plain_row(Db *db, const Table *t, const Insert *ins, Value *vals, DbError *err) {
    Arena *a = &db->stmt_arena;
    Insert *own = arena_alloc(a, sizeof *own);
    *own = *ins;
    own->select = NULL;
    own->ncols = 0;
    const char **cols = arena_alloc(a, sizeof *cols * (size_t)(ins->ncols + 1));
    uint32_t *offs = arena_alloc(a, sizeof *offs * (size_t)(ins->ncols + 1));
    Value *v = arena_alloc(a, sizeof *v * (size_t)(ins->ncols + 1)), **row = arena_alloc(a, sizeof *row * 2);
    for (int i = 0; i < ins->ncols; i++) {
        if (table_find_column(t, ins->cols[i]) < 0 && !is_rowid_name(ins->cols[i])) continue;
        cols[own->ncols] = ins->cols[i];
        offs[own->ncols] = ins->col_offs[i];
        v[own->ncols++] = vals[i];
    }
    row[0] = v;
    own->cols = cols;
    own->col_offs = offs;
    own->lits = row;
    own->rows = arena_alloc(a, sizeof *own->rows * 2);
    own->nrows = 1;
    own->row_len = own->ncols;
    Stmt st = {.kind = ST_INSERT, .insert = own, .off = ins->table_off};
    return run_stmt(db, &st, err);
}

bool fts_command(Db *db, const Table *t, const Insert *ins, Output *out, DbError *err) {
    const uint32_t off = ins->col_offs[0];
    Given g;
    bool ok = given_rows(db, ins, &g, err);
    if (ok && g.n != ins->ncols) ok = db_error(err, "syntax_error", off, "%d values for %d columns", g.n, ins->ncols);
    if (!ok || !g.rows.len) {
        vec_free(&g.rows);
        if (ok) out_changes(out, 0);
        return ok;
    }
    const char *name = arena_strndup(&db->stmt_arena, t->name, strlen(t->name));
    const bool undo = g.rows.len > 1 || (table_cold(t) && !db->in_txn); /* (stand-ins stay within a transaction: cold_txn.c) */
    if (undo) txn_stmt_begin(db);
    bool plain = false;
    for (size_t r = 0; r < g.rows.len && ok; r++) {
        Value cmd = v_null(), arg = v_null(), rowid = v_null();
        for (int i = 0; i < ins->ncols; i++) {
            const Value v = g.rows.items[r][i];
            if (table_find_column(t, ins->cols[i]) >= 0) continue; /* (the old text) */
            if (is_rowid_name(ins->cols[i])) rowid = apply_affinity(&db->stmt_arena, v, AFF_INTEGER);
            else if (same_name(ins->cols[i], "rank")) arg = v;
            else cmd = v;
        }
        plain |= cmd.type == VT_NULL;
        ok = cmd.type == VT_NULL ? plain_row(db, t, ins, g.rows.items[r], err) : run_command(db, t, cmd, arg, rowid, off, err);
        t = table_def_in(db, name, 0);
    }
    if (undo) txn_stmt_end(db, ok);
    if (ok && !plain) db->last_insert_rowid = 0;
    if (ok) out_changes(out, (long long)g.rows.len);
    vec_free(&g.rows);
    return ok;
}
