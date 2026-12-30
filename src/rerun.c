/* A subquery's runs after the first one, which bound it: from what that made
 * ready (ReadySelect), with the rows of its FROM items that change from run to
 * run made anew. Memory: a run's values go with it (Db.run_arena); the tables
 * and what is bound are the statement's. */
#include "fts_match.h"
#include "func_json.h"
#include "rows.h"
#include "select_int.h"

bool select_ready(const Select *s) {
    if (!s->compound) return s->ready && s->ready->of == s;
    if (!s->correlated || s->nctes) return false;
    for (const Select *c = s->compound; c; c = c->next) {
        if (!c->part_again || c->compound || !select_ready(c)) return false;
    }
    return true;
}

/* The WITH table whose rows t has, of s or of a query that runs it as an item
 * of its FROM. */
static Cte *own_with(const Select *s, const Table *t) {
    for (; s; s = s->reader) {
        for (int i = 0; i < s->nctes; i++) {
            if (s->ctes[i].table == t) return &s->ctes[i];
        }
    }
    return NULL;
}

/* Every run after the first of a correlated subquery that reads tables in
 * memory: what the first one bound and looked up holds for all of them
 * (nothing changes while the statement runs), and what a run allocates goes
 * with it (Db.run_arena; subquery.c run_sub). */
bool ready_can_again(Db *db, const Select *s, ReadySelect *r) {
    if (r->as) {
        ReadySelect as = *r->as;
        return !s->ready && ready_can_again(db, as.of, &as);
    }
    if (s->ready || !(db->memo || db->steady) || db->dry || db->plan || s->nested) return false;
    if (!s->part_again && (!s->correlated || s->next)) return false;
    if (r->sl->n > 1 && !s->plan) return false;
    for (int k = 0; k < r->sl->n; k++) {
        const Source *src = &r->sl->src[k];
        const Table *t = src->t;
        if (s->from[k].is_func && s->from[k].lateral && t != s->from[k].kept) {
            if (!table_function_refills(&s->from[k])) return false;
            r->made = true;
            continue;
        }
        if (s->from[k].sub && t != s->from[k].kept) {
            if (!s->from[k].sub->correlated || !select_ready(s->from[k].sub)) return false;
            r->made = true;
            continue;
        }
        Cte *own = t != s->from[k].kept && (t->gen || t->again) ? own_with(s, t) : NULL;
        if (own && cte_can_again(own, t)) {
            s->from[k].recurs = own;
            r->made = true;
            continue;
        }
        if (src->lateral || t->gen || table_cold(t) || t->stream || t->origin || t->partial || t->view_sql) return false;
        if (t != s->from[k].kept && !t->of_step && catalog_find(&db->catalog, t->name) != t) return false;
    }
    return true;
}

/* Item it's rows for this run: is it such an item? */
static bool made_item(const FromItem *it) { return (it->is_func && it->lateral) || (it->sub && !it->kept) || it->recurs; }

static void put_away(Table *t);

static bool as_it_is(RowSink *k, int ncols, const char *const *names) {
    (void)k, (void)ncols, (void)names;
    return true;
}

/* The rows of a correlated subquery in FROM, for the current row of the
 * queries around ctx's. */
static bool subquery_again(FromItem *it, EvalCtx *ctx, Table *t) {
    Db *db = ctx->db;
    put_away(t);
    t->last_rowid = 0;
    table_touch(t);
    TableSink ts = {.db = db, .t = t};
    for (int c = 0; c < t->ncols; c++) ts.reals = ts.reals || (t->cols[c].aff == AFF_REAL && !t->cols[c].no_aff);
    RowSink sink = {.begin = as_it_is, .row = table_sink_row, .ud = &ts, .err = ctx->err, .typed = true};
    db->rerun = it->sub;
    const bool ok = run_select(db, it->sub, &sink, ctx->err, ctx->parent);
    row_bulk_end(&ts.rows);
    return ok;
}

/* What its MATCHes know is this run's (of a keyword table). */
static void forget_matches(const SourceList *sl) {
    for (int k = 0; k < sl->n; k++) {
        if (sl->src[k].t->fts) fts_match_forget(sl->src[k].match);
    }
}

static bool ready_run(Db *db, Select *s, RowSink *sink, DbError *err, EvalCtx *outer) {
    ReadySelect *r = s->ready;
    db->rerun = NULL;
    EvalCtx ctx = {.arena = &db->run_arena, .keep = &db->stmt_arena, .err = err, .subquery = subquery_hook, .db = db,
                   .parent = outer, .sel = s, .scope = r->sl};
    bool more;
    if (s->values) return values_rows(s, &ctx, r, sink, false, &more) && more;
    for (int k = 0; k < r->sl->n && r->made; k++) {
        bool ok = true;
        FromItem *it = &s->from[k];
        if (!made_item(it) || r->sl->src[k].lateral) continue; /* (that one runs for each row: scan.c) */
        if (it->recurs) ok = cte_again(it->recurs, r->sl->src[k].t, &ctx);
        else if (it->sub) ok = subquery_again(it, &ctx, r->sl->src[k].t);
        else table_function_again(it, &ctx, r->sl->src[k].t, &ok);
        if (!ok) return false;
    }
    int64_t limit, offset;
    if (!ready_limits(s, &ctx, &limit, &offset) || !ready_begin(r, sink)) return false;
    if (r->as) {
        r = r->as;
        s = (Select *)r->of;
        ctx.sel = s;
        ctx.scope = r->sl;
    }
    return ready_rows(s, r, &ctx, limit, offset, sink);
}

bool ready_again(Db *db, Select *s, RowSink *sink, DbError *err, EvalCtx *outer) {
    forget_matches(s->ready->sl);
    const bool ok = ready_run(db, s, sink, err, outer);
    forget_matches(s->ready->sl);
    return ok;
}

static void put_away(Table *t) {
    for (size_t i = 0; t && i < t->rows.len; i++) {
        Row *r = t->rows.items[i];
        for (int c = 0; c < t->ncols; c++) {
            if (r->vals[c].type == VT_TEXT) json_unmark(r->vals[c].u.s);
        }
        row_unref(r);
    }
    if (t) t->rows.len = 0;
}

/* The rows of the first run stay until the statement ends: its result may
 * point into them. */
void ready_keep_first(Db *db, const Select *s) {
    for (int k = 0; k < s->nfrom; k++) {
        const FromItem *it = &s->from[k];
        if (!made_item(it)) continue;
        Table *from[2] = {s->ready->sl->src[k].t, it->past}, *stay = table_new("(rows)");
        for (int j = 0; j < 2; j++) {
            for (size_t i = 0; from[j] && i < from[j]->rows.len; i++) rows_push(stay, from[j]->rows.items[i]);
            if (from[j]) from[j]->rows.len = 0;
        }
        vec_push(&db->temps, stay);
    }
}

bool ready_makes_rows(const Select *s) {
    if (!s->compound) return s->ready->made;
    for (const Select *c = s->compound; c; c = c->next) {
        if (c->ready->made) return true;
    }
    return false;
}

void ready_put_away(const Select *s) {
    for (const Select *c = s->compound; c; c = c->next) {
        if (c->ready->made) ready_put_away(c);
    }
    for (int k = 0; k < s->nfrom; k++) {
        const FromItem *it = &s->from[k];
        if (!made_item(it)) continue;
        if (it->sub && ready_makes_rows(it->sub)) ready_put_away(it->sub);
        put_away(s->ready->sl->src[k].t);
        put_away(it->past);
    }
}
