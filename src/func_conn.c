/* Functions about the connection, as SQLite's: last_insert_rowid(),
 * changes(), total_changes(), sqlite_version() (Db counters set by
 * exec.c and the INSERT code). Never cached as constants (nondet). */
#include "func_conn.h"

#include "exec_int.h"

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

/* RAISE(IGNORE), RAISE(ABORT | FAIL | ROLLBACK, message): in triggers only (parser.c). */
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
};
const size_t n_conn_functions = sizeof conn_functions / sizeof conn_functions[0];
