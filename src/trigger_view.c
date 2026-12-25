/* INSERT, UPDATE and DELETE on a view: its INSTEAD OF triggers are run for
 * the rows that the view shows (trigger.h). */
#include "trigger_int.h"

#include <string.h>

static bool same(const char *a, const char *b) { return ascii_casecmp_n(a, strlen(a), b, strlen(b)) == 0; }

/* The rows of a query over a view, kept with the names of its columns. */
typedef struct ViewRows {
    Arena *a;
    int n;
    const char **names;
    int *aff, *colls; /* the columns' types and collations */
    VEC(Value *) rows;
} ViewRows;

static bool view_begin(RowSink *k, int ncols, const char *const *names) {
    ViewRows *v = k->ud;
    v->n = ncols;
    v->names = arena_alloc(v->a, sizeof *v->names * (size_t)(ncols + 1));
    v->aff = arena_alloc(v->a, sizeof *v->aff * (size_t)(ncols + 1));
    v->colls = arena_alloc(v->a, sizeof *v->colls * (size_t)(ncols + 1));
    for (int i = 0; i < ncols; i++) {
        v->names[i] = arena_strndup(v->a, names[i], strlen(names[i]));
        v->aff[i] = k->aff && k->aff[i] > 0 ? k->aff[i] : AFF_NONE;
        v->colls[i] = k->colls && k->colls[i] > 0 ? k->colls[i] : 0;
    }
    return true;
}

static bool view_row(RowSink *k, const Value *vals) {
    ViewRows *v = k->ud;
    Value *c = arena_alloc_raw(v->a, sizeof(Value) * (size_t)(v->n + 1));
    for (int i = 0; i < v->n; i++) c[i] = value_copy(v->a, vals[i]);
    vec_push(&v->rows, c);
    return true;
}

/* SELECT v.*, more … FROM v [, those of others] WHERE where [LIMIT 0] */
static bool view_rows(Db *db, const char *view, const char *alias, uint32_t off, Expr *const *more, int nmore, const Select *others, Expr *where, bool none, ViewRows *v, DbError *err) {
    Arena *a = &db->stmt_arena;
    *v = (ViewRows){.a = a};
    Expr *star = arena_alloc(a, sizeof *star), *zero = arena_alloc(a, sizeof *zero);
    *star = (Expr){.kind = EX_STAR, .off = off, .table = others ? alias ? alias : view : NULL};
    *zero = (Expr){.kind = EX_LITERAL, .lit = v_int(0), .off = off};
    ResultCol *cols = arena_alloc(a, sizeof *cols * (size_t)(nmore + 2));
    cols[0] = (ResultCol){star, NULL, "*"};
    for (int i = 0; i < nmore; i++) cols[1 + i] = (ResultCol){more[i], NULL, "value"};
    const int n = others ? others->nfrom : 0;
    FromItem *from = arena_alloc(a, sizeof *from * (size_t)(n + 1));
    *from = (FromItem){.name = view, .alias = alias, .off = off, .real = true};
    if (n) memcpy(from + 1, others->from, sizeof *from * (size_t)n);
    if (n && !from[1].on && from[1].join == JOIN_INNER && !from[1].natural) from[1].join = JOIN_CROSS, from[1].comma = true;
    Select *q = arena_alloc(a, sizeof *q);
    *q = (Select){.off = off, .cols = cols, .ncols = 1 + nmore, .from = from, .nfrom = 1 + n, .where = where, .limit = none ? zero : NULL};
    RowSink sink = {.begin = view_begin, .row = view_row, .ud = v, .err = err};
    return run_select(db, q, &sink, err, NULL);
}

static int view_column(const ViewRows *v, int n, const char *name) {
    for (int i = 0; i < n; i++) {
        if (same(v->names[i], name)) return i;
    }
    return -1;
}

static bool no_view_column(const char *view, const char *name, uint32_t off, const ViewRows *v, int n, const char *message, DbError *err) {
    if (message) db_error(err, "no_such_column", off, message, view, name);
    else db_error(err, "no_such_column", off, "no such column: %s", name);
    NameHint h;
    name_hint_init(&h, name);
    for (int i = 0; i < n; i++) name_hint_add(&h, v->names[i]);
    name_hint_set(&h, err, "columns");
    return false;
}

typedef struct NewRows {
    Arena *a;
    int n, want;
    uint32_t off;
    const char *view;
    VEC(Value *) rows;
} NewRows;

static bool given_begin(RowSink *k, int ncols, const char *const *names) {
    (void)names;
    NewRows *r = k->ud;
    r->n = ncols;
    if (ncols == r->want) return true;
    db_error(k->err, "syntax_error", r->off, "table %s has %d columns but %d values were supplied", r->view, r->want, ncols);
    db_error_hint(k->err, "expected %d values per row, found %d", r->want, ncols);
    return false;
}

static bool given_row(RowSink *k, const Value *vals) {
    NewRows *r = k->ud;
    Value *c = arena_alloc_raw(r->a, sizeof(Value) * (size_t)(r->n + 1));
    for (int i = 0; i < r->n; i++) c[i] = value_copy(r->a, vals[i]);
    vec_push(&r->rows, c);
    return true;
}

bool trig_no_row(Db *db, const Table *t, TrigRow *r, DbError *err) {
    Arena *a = &db->stmt_arena;
    if (!t->view_sql) {
        Value *none = arena_alloc(a, sizeof *none * (size_t)(t->ncols + 1)); /* (NULLs) */
        *r = trig_row(db, t, none, v_null());
        return true;
    }
    ViewRows v;
    if (!view_rows(db, t->name, NULL, 0, NULL, 0, NULL, NULL, true, &v, err)) return false;
    *r = (TrigRow){v.n, v.names, arena_alloc(a, sizeof(Value) * (size_t)(v.n + 1)), v.colls, false, v_null(), -1};
    return true;
}

bool trig_view_insert(Db *db, const Insert *ins, const TrigSet *s, uint32_t off, Output *out, DbError *err) {
    Arena *a = &db->stmt_arena;
    ViewRows v;
    if (!view_rows(db, ins->table, NULL, ins->table_off, NULL, 0, NULL, NULL, true, &v, err)) return false;
    vec_free(&v.rows);
    int *target = arena_alloc(a, sizeof *target * (size_t)(ins->ncols + v.n + 1));
    for (int i = 0; i < ins->ncols; i++) {
        target[i] = view_column(&v, v.n, ins->cols[i]);
        if (target[i] < 0) return no_view_column(ins->table, ins->cols[i], ins->col_offs[i], &v, v.n, "table %s has no column named %s", err);
    }
    for (int i = 0; i < v.n && !ins->cols; i++) target[i] = i;
    NewRows r = {.a = a, .want = ins->cols ? ins->ncols : v.n, .off = off, .view = ins->table};
    RowSink sink = {.begin = given_begin, .row = given_row, .ud = &r, .err = err};
    bool ok = ins->select ? run_select(db, ins->select, &sink, err, NULL) : given_begin(&sink, ins->row_len, NULL);
    EvalCtx ctx;
    eval_ctx_for(&ctx, db, NULL, err);
    Value *vals = arena_alloc(a, sizeof(Value) * (size_t)(ins->row_len + 1));
    for (int k = 0; k < ins->nrows && ok && !ins->select; k++) {
        for (int i = 0; i < ins->row_len && ok; i++) {
            if (ins->lits && ins->lits[k]) vals[i] = ins->lits[k][i];
            else ok = bind_expr(ins->rows[k][i], NULL, err) && eval_expr(&ctx, ins->rows[k][i], &vals[i]);
        }
        if (ok) given_row(&sink, vals);
    }
    trig_start(db);
    for (size_t k = 0; k < r.rows.len && ok; k++) {
        Value *full = arena_alloc(a, sizeof(Value) * (size_t)(v.n + 1));
        for (int i = 0; i < r.want; i++) full[target[i]] = r.rows.items[k][i];
        const TrigRow nw = {v.n, v.names, full, v.colls, true, v_int(-1), -1};
        bool skip;
        ok = trig_fire(db, s, TR_INSTEAD, &nw, NULL, ins->conflict, &skip, err);
    }
    vec_free(&r.rows);
    return trig_finish(db, ok, 0, out, err);
}

bool trig_view_update(Db *db, Update *u, const TrigSet *s, uint32_t off, Output *out, DbError *err) {
    (void)off;
    Arena *a = &db->stmt_arena;
    ViewRows v;
    if (!view_rows(db, u->table, u->alias, u->table_off, u->exprs, u->n, u->from, u->where, false, &v, err)) return false;
    const int n = v.n - u->n;
    int *target = arena_alloc(a, sizeof *target * (size_t)(u->n + 1));
    bool ok = true;
    for (int i = 0; i < u->n && ok; i++) {
        target[i] = view_column(&v, n, u->cols[i]);
        if (target[i] < 0) ok = no_view_column(u->table, u->cols[i], u->col_offs[i], &v, n, NULL, err);
    }
    trig_start(db);
    for (size_t k = 0; k < v.rows.len && ok; k++) {
        const Value *was = v.rows.items[k];
        Value *now = arena_alloc_raw(a, sizeof(Value) * (size_t)(n + 1));
        memcpy(now, was, sizeof(Value) * (size_t)n);
        for (int i = 0; i < u->n; i++) now[target[i]] = apply_affinity(a, was[n + i], (Affinity)v.aff[target[i]]);
        const TrigRow old = {n, v.names, was, v.colls, false, v_null(), -1}, nw = {n, v.names, now, v.colls, false, v_null(), -1};
        bool skip;
        ok = trig_fire(db, s, TR_INSTEAD, &nw, &old, u->conflict, &skip, err);
    }
    vec_free(&v.rows);
    return trig_finish(db, ok, 0, out, err);
}

bool trig_view_delete(Db *db, Delete *d, const TrigSet *s, Output *out, DbError *err) {
    ViewRows v;
    if (!view_rows(db, d->table, d->alias, d->table_off, NULL, 0, NULL, d->where, false, &v, err)) return false;
    bool ok = true;
    trig_start(db);
    for (size_t k = 0; k < v.rows.len && ok; k++) {
        const TrigRow old = {v.n, v.names, v.rows.items[k], v.colls, false, v_null(), -1};
        bool skip;
        ok = trig_fire(db, s, TR_INSTEAD, NULL, &old, OC_NONE, &skip, err);
    }
    vec_free(&v.rows);
    return trig_finish(db, ok, 0, out, err);
}
