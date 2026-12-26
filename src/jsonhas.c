/* Is a value among the elements of a JSON list?
 *   EXISTS (SELECT 1 FROM json_each(t.meta, '$.tags') WHERE value = 'a')
 *   'a' IN (SELECT value FROM json_each(t.meta, '$.tags'))
 * are run as a function of the row (its name, json_has, is known to nobody
 * else): the elements are looked at in the text, without a table of them
 * and a query over it; and what is a function of the row can be kept
 * (computed.h). Also the way through a document's elements that json_each()
 * itself takes. */
#include "jsonhas.h"

#include <string.h>

#include "exec_int.h"
#include "func_json.h"
#include "functions.h"
#include "jsonskim.h"
#include "textutil.h"

/* The rows of json_each(doc, path) from the one array or object at the path,
 * without a tree of the rest of the text. False: not so plain (jsonskim.h). */
static bool skimmed(EvalCtx *ctx, Value doc, Value path, bool paths, JvRowFn fn, void *ud) {
    SkimStep step[SKIM_STEPS];
    Jv at;
    if (doc.type != VT_TEXT || path.type != VT_TEXT) return false;
    const int n = json_skim_path(path.u.s, path.n, step);
    if (n < 1) return false; /* (all of it is read anyway) */
    const SkimRc rc = json_skim(doc.u.s, doc.n, step, n, &at);
    if (rc != SKIM_FOUND) return rc == SKIM_NONE;
    if (at.t != JV_ARRAY && at.t != JV_OBJECT) {
        fn(ud, &at, v_null(), 0, -1, path.u.s, path.n, path.u.s, path.n);
        return true;
    }
    const Jv *j = jv_parse(ctx->arena, at.s, at.n, NULL);
    if (j) jv_each(ctx->arena, j, path.u.s, path.n, paths, fn, ud);
    return j != NULL;
}

bool json_elements(EvalCtx *ctx, Value doc, Value path, const EachHow *how, JvRowFn fn, void *ud) {
    DbError *err = ctx->err;
    if (doc.type == VT_NULL || path.type == VT_NULL) return true;
    if (!how->tree && !how->ids && skimmed(ctx, doc, path, how->paths, fn, ud)) return true;
    Jv *j = json_tree_of(ctx, doc);
    if (!j) {
        db_error(err, "syntax_error", how->doc_off, "malformed JSON");
        db_error_hint(err, "expected JSON text such as '{\"a\": 1}' or '[1, 2]'");
        return false;
    }
    const Value pt = value_to_text(ctx->arena, path);
    if (jv_walk(ctx->arena, j, pt.u.s, pt.n, how->tree, fn, ud) != JV_PATHERR) return true;
    db_error(err, "syntax_error", how->path_off, "bad JSON path: '%.*s'", (int)pt.n, pt.u.s);
    db_error_hint(err, "a JSON path starts with $, then .key, .\"key\", [index] or [#-n], e.g. '$.a[0]'");
    return false;
}

/* ---- the function ---- */

enum { MODE, DOC, PATH, WANTED }; /* its arguments: 1 for IN, else EXISTS; the document; the path; the values */

typedef struct Look {
    EvalCtx *ctx;
    const Value *want;
    int n;
    bool found, null, any;
} Look;

static void look_at(void *ud, const Jv *v, Value key, int64_t id, int64_t parent, const char *fullkey, size_t fklen, const char *path, size_t plen) {
    (void)key, (void)id, (void)parent, (void)fullkey, (void)fklen, (void)path, (void)plen;
    Look *k = ud;
    k->any = true;
    k->null = k->null || v->t == JV_NULL;
    if (k->found || v->t == JV_NULL) return;
    const bool plain = v->t == JV_TEXT && !(v->n && memchr(v->s, '\\', v->n));
    const Value x = plain ? v_text(v->s, v->n) : jv_to_sql(k->ctx->arena, v);
    for (int i = 0; i < k->n && !k->found; i++) k->found = k->want[i].type != VT_NULL && value_compare(x, k->want[i]) == 0;
}

static bool fn_json_has(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    Look k = {.ctx = ctx, .want = argv + WANTED, .n = argc - WANTED};
    const EachHow how = {.doc_off = call->args[DOC]->off, .path_off = call->args[PATH]->off};
    if (!json_elements(ctx, argv[DOC], argv[PATH], &how, look_at, &k)) return false;
    const bool in = argv[MODE].u.i;
    *out = in && k.any && !k.found && (k.null || argv[WANTED].type == VT_NULL) ? v_null() : v_int(k.found);
    return true;
}

static const FuncDef json_has = {"json_has", WANTED + 1, -1, fn_json_has, false};

const FuncDef *json_has_def(void) { return &json_has; }

/* ---- the queries it stands for ---- */

static bool same(const char *x, const char *y) { return ascii_casecmp_n(x, strlen(x), y, strlen(y)) == 0; }

/* e is `value` of the subquery's only table. */
static bool is_value(const Expr *e, const FromItem *it) {
    return e->kind == EX_COLUMN && e->name && same(e->name, "value") && (!e->table || same(e->table, it->alias ? it->alias : it->name));
}

/* A result column that EXISTS need not work out, and that makes no groups. */
static bool idle(const Expr *e) { return e && (e->kind == EX_LITERAL || e->kind == EX_STAR || e->kind == EX_COLUMN); }

static Expr *literal(Arena *a, const Expr *at, Value v) {
    Expr *e = arena_alloc(a, sizeof *e);
    *e = (Expr){.kind = EX_LITERAL, .lit = v, .off = at->off, .end = at->end, .bound = true};
    return e;
}

/* The values that `value` is compared with in w, into *want; how many, 0: something else. */
static int wanted(const Expr *w, const FromItem *it, Expr *const **want, Expr **one) {
    if (!w || w->negated || w->rown || w->sub) return 0;
    if (w->kind == EX_BINARY && w->op == OP_EQ) {
        const bool first = is_value(w->a, it);
        if (!first && !is_value(w->b, it)) return 0;
        *one = first ? w->b : w->a;
        *want = one;
        return (*one)->kind == EX_LITERAL;
    }
    if (w->kind != EX_IN || !is_value(w->a, it)) return 0;
    for (int i = 0; i < w->nargs; i++) {
        if (w->args[i]->kind != EX_LITERAL) return 0;
    }
    *want = w->args;
    return w->nargs;
}

/* e as such a call, in place. */
static void turn(Arena *a, Expr *e) {
    const Select *q = e->sub;
    const bool in = e->kind == EX_IN;
    if (!q || (!in && e->kind != EX_EXISTS) || e->rown || q->compound || q->next || q->values || q->nctes || q->ngroup || q->having || q->nwin || q->offset || q->nfrom != 1) return;
    const FromItem *it = &q->from[0];
    if (!it->is_func || !it->name || !same(it->name, "json_each") || it->nargs < 1 || it->nargs > 2 || it->on) return;
    Expr *one = NULL, *const *want = &one;
    int n = 1;
    if (in) {
        if (e->nargs || q->ncols != 1 || !q->cols[0].e || !is_value(q->cols[0].e, it) || q->where || q->limit || e->a->kind != EX_LITERAL) return;
        one = e->a;
    } else {
        for (int i = 0; i < q->ncols; i++) {
            if (!idle(q->cols[i].e)) return;
        }
        if (q->limit && !(q->limit->kind == EX_LITERAL && q->limit->lit.type == VT_INT && !q->limit->bound && q->limit->lit.u.i > 0)) return;
        if ((n = wanted(q->where, it, &want, &one)) < 1) return;
    }
    Expr **args = arena_alloc(a, sizeof *args * (size_t)(n + WANTED + 1));
    args[MODE] = literal(a, e, v_int(in));
    args[DOC] = it->args[0];
    args[PATH] = it->nargs > 1 ? it->args[1] : literal(a, it->args[0], v_text("$", 1));
    for (int i = 0; i < n; i++) args[WANTED + i] = want[i];
    const bool no = e->negated;
    Expr *f = no ? arena_alloc(a, sizeof *f) : e;
    const Expr call = {.kind = EX_FUNC, .name = json_has.name, .fdef = &json_has, .args = args, .nargs = n + WANTED, .off = e->off, .end = e->end, .height = e->height};
    *f = call;
    if (no) *e = (Expr){.kind = EX_UNARY, .op = OP_NOT, .a = f, .off = call.off, .end = call.end, .height = call.height};
}

/* e's subqueries that read the lists of rows of this query (those of others see to theirs when they run). */
static void each(Arena *a, Expr *e) {
    if (!e) return;
    if (e->sub) turn(a, e);
    if (e->kind == EX_FUNC && e->fdef == &json_has) return;
    each(a, e->a);
    each(a, e->b);
    each(a, e->c);
    for (int i = 0; i < e->nargs; i++) each(a, e->args[i]);
}

void json_has_turn(Select *s, Arena *a) {
    if (!s->nfrom) return;
    each(a, s->where);
    each(a, s->having);
    for (int i = 0; i < s->nfrom; i++) each(a, s->from[i].on);
    for (int i = 0; i < s->ncols; i++) each(a, s->cols[i].e);
    for (int i = 0; i < s->norder; i++) each(a, s->order[i].e);
}
