/* FROM lists: building the sources and iterating over joined rows
 * (nested loops). See exec_int.h. */
#include "exec_int.h"

#include <stdlib.h>
#include <string.h>

/* FROM (SELECT …): the result becomes a temporary table. */
typedef struct TableSink {
    Db *db;
    Table *t;
} TableSink;

static bool table_sink_begin(RowSink *k, int ncols, const char *const *names) {
    TableSink *ts = k->ud;
    ts->t = table_new("(subquery)");
    vec_push(&ts->db->temps, ts->t);
    for (int i = 0; i < ncols; i++) table_add_column(ts->t, names[i], "");
    return true;
}

static bool table_sink_row(RowSink *k, const Value *vals) {
    TableSink *ts = k->ud;
    table_insert(ts->t, vals);
    return true;
}

static Table *open_source(Db *db, FromItem *it, EvalCtx *ctx) {
    if (it->sub) {
        TableSink ts = {db, NULL};
        RowSink sink = {table_sink_begin, table_sink_row, &ts, ctx->err};
        /* a FROM subquery sees the enclosing queries, not its siblings */
        if (!run_select(db, it->sub, &sink, ctx->err, ctx->parent)) return NULL;
        return ts.t;
    }
    if (it->is_func) {
        Table *t = table_function(it, ctx);
        if (t) vec_push(&db->temps, t);
        return t;
    }
    Table *t = catalog_find(&db->catalog, it->name);
    if (!t && ascii_casecmp_n(it->name, strlen(it->name), "minidb_methods", 14) == 0) {
        t = methods_table();
        vec_push(&db->temps, t);
    }
    if (!t) db_error(ctx->err, "no_such_table", it->off, "no such table: %s", it->name);
    return t;
}

static Expr *column_ref(Arena *a, const SourceList *sl, int k, int c, uint32_t off) {
    Expr *e = arena_alloc(a, sizeof(Expr));
    e->kind = EX_COLUMN;
    e->off = off;
    e->name = sl->src[k].t->cols[c].name;
    e->col = sl->src[k].base + c;
    e->aff = sl->src[k].t->cols[c].aff;
    return e;
}

/* JOIN … USING (cols) → ON left.col = right.col AND …; the right columns
 * are hidden from * and from unqualified names. */
static bool apply_using(Arena *a, SourceList *sl, FromItem *items, int k, DbError *err) {
    FromItem *it = &items[k];
    Source *r = &sl->src[k];
    bool build = it->on == NULL; /* a re-run subquery keeps its ON from the first run */
    for (int u = 0; u < it->nusing; u++) {
        const char *name = it->using_cols[u];
        int rc = table_find_column(r->t, name);
        int lk = -1, lc = -1;
        for (int j = 0; j < k && lk < 0; j++) {
            int c = table_find_column(sl->src[j].t, name);
            if (c >= 0 && !(sl->src[j].hidden && sl->src[j].hidden[c])) {
                lk = j;
                lc = c;
            }
        }
        if (rc < 0 || lk < 0) {
            return db_error(err, "no_such_column", it->using_offs[u],
                            "cannot join using column %s - column not present in both tables", name);
        }
        if (!r->hidden) r->hidden = arena_alloc(a, sizeof(bool) * (size_t)(r->t->ncols + 1));
        r->hidden[rc] = true;
        if (!build) continue;
        Expr *eq = arena_alloc(a, sizeof(Expr));
        eq->kind = EX_BINARY;
        eq->op = OP_EQ;
        eq->off = it->using_offs[u];
        eq->a = column_ref(a, sl, lk, lc, eq->off);
        eq->b = column_ref(a, sl, k, rc, eq->off);
        if (it->on) {
            Expr *and = arena_alloc(a, sizeof(Expr));
            and->kind = EX_BINARY;
            and->op = OP_AND;
            and->off = eq->off;
            and->a = it->on;
            and->b = eq;
            it->on = and;
        } else {
            it->on = eq;
        }
    }
    return true;
}

bool build_sources(Db *db, Select *s, SourceList *sl, EvalCtx *ctx) {
    Arena *a = ctx->arena;
    memset(sl, 0, sizeof *sl);
    sl->n = s->nfrom;
    sl->src = arena_alloc(a, sizeof(Source) * (size_t)(s->nfrom + 1));
    for (int k = 0; k < s->nfrom; k++) {
        FromItem *it = &s->from[k];
        Table *t = open_source(db, it, ctx);
        if (!t) return false;
        sl->src[k].t = t;
        sl->src[k].name = it->alias ? it->alias : t->name;
        if (it->sub && !it->alias) sl->src[k].name = "";
        sl->src[k].base = sl->width;
        sl->width += t->ncols + 1;
    }
    /* USING columns refer to earlier sources, so wide offsets must exist;
     * with one source there is no join to apply. */
    for (int k = 1; k < s->nfrom; k++) {
        if (s->from[k].nusing && !apply_using(a, sl, s->from, k, ctx->err)) return false;
        if (s->from[k].nusing) continue; /* ON built from USING is bound */
        if (!bind_expr(s->from[k].on, sl, ctx->err)) return false;
    }
    return true;
}

void scan_init(Scan *sc, const SourceList *sl, const FromItem *items, EvalCtx *ctx) {
    memset(sc, 0, sizeof *sc);
    sc->sl = sl;
    sc->items = items;
    sc->ctx = ctx;
    if (sl->n > 1) {
        sc->wide = arena_alloc(ctx->arena, sizeof(Value) * (size_t)(sl->width + 1));
        sc->pos = arena_alloc(ctx->arena, sizeof(long) * (size_t)sl->n);
        sc->matched = arena_alloc(ctx->arena, sizeof(bool) * (size_t)sl->n);
        ctx->row = sc->wide;
    }
}

static void fill(Scan *sc, int k, const Row *r) {
    const Source *s = &sc->sl->src[k];
    Value *dst = sc->wide + s->base;
    if (r) {
        memcpy(dst, r->vals, sizeof(Value) * (size_t)s->t->ncols);
        dst[s->t->ncols] = v_int(r->rowid);
    } else {
        memset(dst, 0, sizeof(Value) * (size_t)(s->t->ncols + 1));
    }
}

/* Nested loops over the sources; level k's ON is checked once levels
 * 0..k are filled. A LEFT JOIN level without any match yields one row of
 * NULLs. */
static bool scan_next_join(Scan *sc, bool *ok) {
    const SourceList *sl = sc->sl;
    int n = sl->n;
    int k;
    if (!sc->started) {
        sc->started = true;
        k = 0;
        sc->pos[0] = -1;
        sc->matched[0] = false;
    } else {
        k = n - 1;
    }
    for (;;) {
        Table *t = sl->src[k].t;
        sc->pos[k]++;
        bool produced = false;
        if (sc->pos[k] < (long)t->rows.len) {
            fill(sc, k, t->rows.items[sc->pos[k]]);
            Expr *on = sc->items[k].on;
            if (on) {
                Value w;
                if (!eval_expr(sc->ctx, on, &w)) {
                    *ok = false;
                    return false;
                }
                if (value_truth(w) != 1) continue;
            }
            sc->matched[k] = true;
            produced = true;
        } else if (sc->items[k].join == JOIN_LEFT && !sc->matched[k]) {
            sc->matched[k] = true;
            fill(sc, k, NULL);
            produced = true;
        }
        if (produced) {
            if (k == n - 1) return true;
            k++;
            sc->pos[k] = -1;
            sc->matched[k] = false;
            continue;
        }
        if (k == 0) return false;
        k--;
    }
}

bool scan_next(Scan *sc, bool *ok) {
    *ok = true;
    if (sc->done) return false;
    const SourceList *sl = sc->sl;
    if (sl->n == 0) {
        sc->done = true;
        return true;
    }
    if (sl->n == 1) {
        Table *t = sl->src[0].t;
        if (sc->next >= t->rows.len) {
            sc->done = true;
            return false;
        }
        const Row *r = t->rows.items[sc->next++];
        sc->ctx->row = r->vals;
        sc->ctx->rowid = r->rowid;
        return true;
    }
    if (!scan_next_join(sc, ok)) {
        sc->done = true;
        return false;
    }
    return true;
}
