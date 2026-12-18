#include "exec.h"
#include "eval.h"
#include "parser.h"
#include "reader.h"
#include "util.h"

#include <stdlib.h>
#include <string.h>

struct Db {
    char *path;      /* NULL for an in-memory database */
    Arena stmt_arena;
};

Db *db_open(const char *path, char *errbuf, size_t errlen) {
    (void)errbuf;
    (void)errlen;
    Db *db = xcalloc(1, sizeof(Db));
    db->path = path ? xstrndup(path, strlen(path)) : NULL;
    arena_init(&db->stmt_arena, 64 * 1024);
    return db;
}

void db_close(Db *db) {
    if (!db) return;
    arena_free(&db->stmt_arena);
    free(db->path);
    free(db);
}

static const char *result_name(const ResultCol *rc) {
    if (rc->alias) return rc->alias;
    if (rc->e->kind == EX_COLUMN) return rc->e->name;
    return rc->text;
}

static bool exec_select(Db *db, const Select *s, Output *out, DbError *err) {
    EvalCtx ctx = {&db->stmt_arena, err};
    const char **names = arena_alloc(&db->stmt_arena, sizeof(char *) * (size_t)(s->ncols + 1));
    Value *row = arena_alloc(&db->stmt_arena, sizeof(Value) * (size_t)(s->ncols + 1));
    for (int i = 0; i < s->ncols; i++) names[i] = result_name(&s->cols[i]);
    out_begin_rows(out, s->ncols, names);
    for (int i = 0; i < s->ncols; i++) {
        if (!eval_expr(&ctx, s->cols[i].e, &row[i])) return false;
    }
    out_row(out, row);
    out_end_rows(out);
    return true;
}

void db_execute(Db *db, const char *text, size_t len, int line, int col, Output *out) {
    DbError err = {0};
    Stmt *st = parse_statement(&db->stmt_arena, text, len, &err);
    bool ok = false;
    if (st) {
        switch (st->kind) {
        case ST_SELECT: ok = exec_select(db, st->select, out, &err); break;
        }
        if (!ok && !err.set) db_error(&err, "internal_error", 0, "statement failed");
    }
    if (err.set) {
        out_discard(out);
        int l, c;
        size_t off = err.off <= len ? err.off : len;
        text_position(text, off, line, col, &l, &c);
        out_error(out, &err, l, c);
    }
    arena_reset(&db->stmt_arena);
}
