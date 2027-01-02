/* What a statement keeps while it changes its rows one by one: byrow.h. */
#include "byrow.h"

#include "ast_copy.h"
#include "select_int.h"

static void mark(Db *db, ByRow *b, Expr *e);

static void mark_all(Db *db, ByRow *b, Expr **e, int n) {
    for (int i = 0; e && i < n; i++) mark(db, b, e[i]);
}

/* x IN (SELECT col FROM t) where t has an index that begins with col (or it
 * is the rowid): SQLite looks each x up there, and so sees t as it is by
 * then. */
static bool looks_up(Db *db, const Expr *e) {
    const Select *s = e->sub;
    if (e->kind != EX_IN || e->rown || s->nfrom != 1 || s->ncols != 1 || s->where || s->distinct || s->compound || s->next || s->ngroup || s->having || s->limit || s->nctes) return false;
    const Expr *col = s->cols[0].e;
    EvalCtx ctx;
    eval_ctx_for(&ctx, db, NULL, NULL);
    const Table *t = sub_table(&ctx, s, 0);
    if (!t || !col || col->kind != EX_COLUMN) return false;
    const int c = table_find_column(t, col->name);
    if (c < 0 || c == t->ipk) return c == t->ipk || names_rowid(t, col->name);
    for (size_t k = 0; k < t->keys.len; k++) {
        if (t->keys.items[k].cols[0] == c) return true;
    }
    return false;
}

static void mark_select(Db *db, ByRow *b, Select *s) {
    for (; s; s = s->next) {
        for (int i = 0; i < s->ncols; i++) mark(db, b, s->cols[i].e);
        for (int i = 0; i < s->norder; i++) mark(db, b, s->order[i].e);
        for (int i = 0; i < s->nfrom; i++) {
            mark(db, b, s->from[i].on);
            mark_all(db, b, s->from[i].args, s->from[i].nargs);
            mark_select(db, b, s->from[i].sub);
        }
        mark(db, b, s->where);
        mark(db, b, s->having);
        mark_all(db, b, s->group, s->ngroup);
        for (int r = 0; r < s->nvalues; r++) mark_all(db, b, s->values[r], s->values_len);
        mark_select(db, b, s->compound);
    }
}

/* The subqueries of e, also those within others that run for every row. */
static void mark(Db *db, ByRow *b, Expr *e) {
    if (!e) return;
    if (e->sub) {
        if (!e->sub->once && !looks_up(db, e)) { /* (else a row's copy changes rows one by one itself) */
            e->sub->once = arena_alloc(&b->arena, sizeof *e->sub->once);
            e->sub->once->a = &b->arena;
        }
        mark_select(db, b, e->sub);
    }
    mark(db, b, e->a);
    mark(db, b, e->b);
    mark(db, b, e->c);
    mark_all(db, b, e->args, e->nargs);
}

void by_row_begin(ByRow *b) {
    *b = (ByRow){0};
    arena_init(&b->arena, 1024);
}

void by_row_reads(Db *db, ByRow *b, Expr *e) { mark(db, b, e); }

void by_row_with(Db *db, ByRow *b) {
    if (b->ctes || !db->ctes.len) return;
    b->nctes = (int)db->ctes.len;
    b->ctes = ast_copy_with(&b->arena, db->ctes.items, b->nctes);
}

void by_row_sees(Db *db, const ByRow *b) {
    if (!b->nctes) return;
    Cte **each = arena_alloc(&db->stmt_arena, sizeof *each * (size_t)b->nctes);
    for (int i = 0; i < b->nctes; i++) each[i] = &b->ctes[i];
    ctes_push(db, ast_copy_with(&db->stmt_arena, each, b->nctes), b->nctes, NULL);
}

void by_row_end(ByRow *b) { arena_free(&b->arena); }

void once_keep(struct Once *o, const Value *vals, size_t n, size_t w) {
    Value *v = arena_alloc_raw(o->a, sizeof *v * (n * w + 1));
    for (size_t i = 0; i < n * w; i++) v[i] = value_copy(o->a, vals[i]);
    o->vals = v;
    o->n = n;
    o->done = true;
}
