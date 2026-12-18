#include "functions.h"
#include "util.h"

#include <string.h>

static bool fn_typeof(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    (void)ctx;
    (void)call;
    (void)argc;
    const char *t = value_type_name(argv[0].type);
    *out = v_text(t, (uint32_t)strlen(t));
    return true;
}

static const FuncDef functions[] = {
    {"typeof", 1, 1, fn_typeof},
};

const FuncDef *find_function(const char *name) {
    size_t n = strlen(name);
    for (size_t i = 0; i < sizeof functions / sizeof *functions; i++) {
        const char *fname = functions[i].name;
        if (ascii_casecmp_n(fname, strlen(fname), name, n) == 0) return &functions[i];
    }
    return NULL;
}

bool call_function(EvalCtx *ctx, const Expr *e, Value *out) {
    const FuncDef *f = find_function(e->name);
    if (!f) {
        return db_error(ctx->err, "no_such_function", e->off, "no such function: %s", e->name);
    }
    if (e->nargs < f->min_args || (f->max_args >= 0 && e->nargs > f->max_args) || e->star_arg) {
        db_error(ctx->err, "wrong_argument_count", e->off,
                 "wrong number of arguments to function %s()", e->name);
        if (f->min_args == f->max_args) {
            db_error_hint(ctx->err, "%s() takes %d argument%s", f->name, f->min_args,
                          f->min_args == 1 ? "" : "s");
        } else if (f->max_args < 0) {
            db_error_hint(ctx->err, "%s() takes at least %d arguments", f->name, f->min_args);
        } else {
            db_error_hint(ctx->err, "%s() takes %d to %d arguments", f->name, f->min_args,
                          f->max_args);
        }
        return false;
    }
    Value stackv[8];
    Value *argv = e->nargs <= 8 ? stackv : arena_alloc(ctx->arena, sizeof(Value) * (size_t)e->nargs);
    for (int i = 0; i < e->nargs; i++) {
        if (!eval_expr(ctx, e->args[i], &argv[i])) return false;
    }
    return f->fn(ctx, e, e->nargs, argv, out);
}
