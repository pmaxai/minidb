/* The maintenance commands of fts5 tables, INSERT INTO docs(docs) VALUES
 * ('optimize'): the posting index always matches the table here, so they
 * have nothing to do beyond checking what was asked for. */
#include "dml.h"

#include <string.h>

#include "eval.h"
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
};

bool is_fts_command(const Table *t, const Insert *ins) {
    if (!t->fts || !ins->cols || ins->select || ins->nups || ins->ncols > 2) return false;
    bool named = false;
    for (int i = 0; i < ins->ncols; i++) {
        if (table_find_column(t, ins->cols[i]) >= 0) return false;
        bool self = same_name(ins->cols[i], t->name);
        if (!self && !same_name(ins->cols[i], "rank")) return false;
        named |= self;
    }
    return named;
}

static bool run_command(const Table *t, Value name, Value arg, uint32_t off, DbError *err) {
    char cmd[32];
    snprintf(cmd, sizeof cmd, "%.*s", name.type == VT_TEXT ? (int)name.n : 0, name.type == VT_TEXT ? name.u.s : "");
    if (same_name(cmd, "rank")) {
        db_error(err, "syntax_error", off, "the rank function of an fts5 table cannot be changed");
        db_error_hint(err, "expected ORDER BY bm25(%s, w1, w2, …) in the query instead: it takes column weights", t->name);
        return false;
    }
    for (size_t i = 0; i < sizeof commands / sizeof *commands; i++) {
        if (!same_name(cmd, commands[i].name)) continue;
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
        Value name = v_null(), arg = v_null();
        const uint32_t off = ins->col_offs[0];
        if (ins->row_len != ins->ncols) {
            return db_error(err, "syntax_error", off, "%d values for %d columns", ins->row_len, ins->ncols);
        }
        for (int i = 0; i < ins->ncols; i++) {
            bool lit = ins->lits && ins->lits[r];
            Expr *e = lit ? NULL : ins->rows[r][i];
            Value v = lit ? ins->lits[r][i] : v_null();
            if (e && (!bind_expr(e, NULL, err) || !eval_expr(&ctx, e, &v))) return false;
            if (same_name(ins->cols[i], "rank")) arg = v;
            else name = v;
        }
        if (!run_command(t, name, arg, off, err)) return false;
    }
    db->last_insert_rowid = 0;
    out_changes(out, ins->nrows);
    return true;
}
