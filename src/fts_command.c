/* The commands of fts5 tables, INSERT INTO docs(docs) VALUES ('optimize'):
 * the posting index always matches the table here, so those for its upkeep
 * have nothing to do beyond checking what was asked for. The others are for
 * tables with external content (FtsTable.content), whose rows are copies:
 * 'rebuild' takes them from the content table again, 'delete' (with the
 * rowid and the old text, as triggers give them) and 'delete-all' remove
 * them. */
#include "dml.h"

#include <string.h>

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
    if (!t->fts || !ins->cols || ins->select || ins->nups) return false;
    bool named = false;
    for (int i = 0; i < ins->ncols; i++) {
        const bool own = table_find_column(t, ins->cols[i]) >= 0 || is_rowid_name(ins->cols[i]); /* (for 'delete') */
        const bool self = !own && same_name(ins->cols[i], t->name);
        if (!own && !self && !same_name(ins->cols[i], "rank")) return false;
        named |= self;
    }
    return named;
}

/* One statement of this file's own. */
static bool run(Db *db, const char *sql, uint32_t off, DbError *err) {
    Output none;
    out_init(&none, NULL, true);
    const char *text = arena_strndup(&db->stmt_arena, sql, strlen(sql));
    Stmt *st = parse_statement(&db->stmt_arena, text, strlen(text), err);
    const bool ok = st && (st->kind == ST_DELETE ? exec_delete(db, st->del, &none, err) : exec_insert(db, st, &none, err));
    out_free(&none);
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

bool fts_command(Db *db, const Table *t, const Insert *ins, Output *out, DbError *err) {
    EvalCtx ctx;
    eval_ctx_for(&ctx, db, NULL, err);
    for (int r = 0; r < ins->nrows; r++) {
        Value name = v_null(), arg = v_null(), rowid = v_null();
        const uint32_t off = ins->col_offs[0];
        if (ins->row_len != ins->ncols) {
            return db_error(err, "syntax_error", off, "%d values for %d columns", ins->row_len, ins->ncols);
        }
        for (int i = 0; i < ins->ncols; i++) {
            bool lit = ins->lits && ins->lits[r];
            Expr *e = lit ? NULL : ins->rows[r][i];
            Value v = lit ? ins->lits[r][i] : v_null();
            if (e && (!bind_expr(e, NULL, err) || !eval_expr(&ctx, e, &v))) return false;
            if (table_find_column(t, ins->cols[i]) >= 0) continue; /* (the old text) */
            if (is_rowid_name(ins->cols[i])) rowid = apply_affinity(&db->stmt_arena, v, AFF_INTEGER);
            else if (same_name(ins->cols[i], "rank")) arg = v;
            else name = v;
        }
        if (!run_command(db, t, name, arg, rowid, off, err)) return false;
        t = db_table(db, ins->table);
    }
    db->last_insert_rowid = 0;
    out_changes(out, ins->nrows);
    return true;
}
