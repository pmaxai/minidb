/* Functions about the connection, as SQLite's: last_insert_rowid(),
 * changes(), total_changes(), sqlite_version() (Db counters set by
 * exec.c and the INSERT code). Never cached as constants (nondet). */
#include "func_conn.h"

#include "exec_int.h"

#include <string.h>
#include <strings.h>

static bool fn_last_insert_rowid(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    (void)call, (void)argc, (void)argv;
    *out = v_int(ctx->db ? ((Db *)ctx->db)->last_insert_rowid : 0);
    return true;
}

static bool fn_changes(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    (void)call, (void)argc, (void)argv;
    *out = v_int(ctx->db ? ((Db *)ctx->db)->last_changes : 0);
    return true;
}

static bool fn_total_changes(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    (void)call, (void)argc, (void)argv;
    *out = v_int(ctx->db ? ((Db *)ctx->db)->total_changes : 0);
    return true;
}

static bool fn_sqlite_version(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    (void)ctx, (void)call, (void)argc, (void)argv;
    *out = v_text("3.53.1", 6); /* (the SQLite whose behaviour minidb follows) */
    return true;
}

static bool fn_sqlite_source_id(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    (void)ctx, (void)call, (void)argc, (void)argv;
    *out = v_text("minidb", 6); /* (SQLite: the date and hash of its source) */
    return true;
}

/* What SQLite's options say of minidb, sorted. */
const char *compile_option(size_t i) {
    static const char *const options[] = {"ENABLE_FTS5", "ENABLE_MATH_FUNCTIONS", "ENABLE_PERCENTILE", "THREADSAFE=1"};
    return i < sizeof options / sizeof *options ? options[i] : NULL;
}

static bool fn_compileoption_get(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    (void)ctx, (void)call, (void)argc;
    const Value i = value_to_numeric(argv[0]);
    const char *o = i.type == VT_INT && i.u.i >= 0 ? compile_option((size_t)i.u.i) : NULL;
    *out = o ? v_text(o, (uint32_t)strlen(o)) : v_null();
    return true;
}

static bool fn_compileoption_used(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    (void)call, (void)argc;
    *out = v_null();
    if (argv[0].type == VT_NULL) return true;
    const Value t = value_to_text(ctx->arena, argv[0]);
    const char *w = arena_strndup(ctx->arena, t.u.s, t.n), *o;
    if (strncasecmp(w, "SQLITE_", 7) == 0) w += 7;
    const size_t n = strlen(w);
    bool used = false; /* (the name, with or without its value) */
    for (size_t i = 0; n && (o = compile_option(i)); i++) used |= strncasecmp(o, w, n) == 0 && (o[n] == 0 || o[n] == '=');
    *out = v_int(used);
    return true;
}

/* RAISE(IGNORE), RAISE(ABORT | FAIL | ROLLBACK, message): in triggers only (parse_func.c). */
static bool fn_raise(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    (void)call;
    *out = v_null();
    return trig_raise((Db *)ctx->db, argv, argc, ctx->err);
}

const FuncDef conn_functions[] = {
    {"raise", 1, 2, fn_raise, true},
    {"last_insert_rowid", 0, 0, fn_last_insert_rowid, true},
    {"changes", 0, 0, fn_changes, true},
    {"total_changes", 0, 0, fn_total_changes, true},
    {"sqlite_version", 0, 0, fn_sqlite_version, false},
    {"sqlite_source_id", 0, 0, fn_sqlite_source_id, false},
    {"sqlite_compileoption_get", 1, 1, fn_compileoption_get, false},
    {"sqlite_compileoption_used", 1, 1, fn_compileoption_used, false},
};
const size_t n_conn_functions = sizeof conn_functions / sizeof conn_functions[0];
