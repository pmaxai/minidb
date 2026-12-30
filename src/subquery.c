/* Subqueries in expressions: running them for the evaluator, EXISTS by a
 * set of the values it looks for, and binding those that never ran. */
#include "colset.h"
#include "byrow.h"
#include "cold.h"
#include "cold_cover.h"
#include "coldhold.h"
#include "colindex.h"
#include "func_json.h"
#include "narrow_int.h"
#include "pipeline.h"
#include "select_int.h"

#include <string.h>

/* Collects the values of the first `want` columns (one with want 0, which
 * takes any number of columns: EXISTS), rows one after another; stops
 * (false without an error) after max rows. */
typedef struct ListSink {
    VEC(Value) vals;
    size_t max;
    bool one_col;
    int want;     /* 0: 1 column (one_col) or any; else exactly this many (row values) */
    bool setrow;  /* UPDATE … SET (a, b) = (SELECT …): SQLite's message for a wrong count */
    uint32_t off;
} ListSink;

static bool list_begin(RowSink *k, int ncols, const char *const *names) {
    (void)names;
    ListSink *ls = k->ud;
    if (ls->want > 0 && ncols != ls->want) {
        if (ls->setrow) return db_error(k->err, "syntax_error", ls->off, "%d columns assigned %d values", ls->want, ncols);
        return db_error(k->err, "syntax_error", ls->off, "sub-select returns %d columns - expected %d", ncols, ls->want);
    }
    if (ls->one_col && ncols != 1) {
        return db_error(k->err, "syntax_error", ls->off, "sub-select returns %d columns - expected 1", ncols);
    }
    return true;
}

static bool list_row(RowSink *k, const Value *vals) {
    ListSink *ls = k->ud;
    if (ls->want > 1) {
        for (int i = 0; i < ls->want; i++) vec_push(&ls->vals, vals[i]);
        return ls->max == 0 || ls->vals.len < ls->max * (size_t)ls->want;
    }
    vec_push(&ls->vals, vals[0]);
    return ls->max == 0 || ls->vals.len < ls->max;
}

static Value *list_room(RowSink *k, size_t n) {
    ListSink *ls = k->ud;
    if (ls->want > 1 || ls->max) return NULL;
    vec_reserve(&ls->vals, ls->vals.len + n);
    ls->vals.len += n;
    return ls->vals.items + ls->vals.len - n;
}

bool sub_local(const Expr *e) {
    if (!e) return true;
    if (e->kind == EX_COLUMN) return e->depth == 0;
    if (e->kind == EX_SUBQUERY && !e->rown && e->sub->ran && !e->sub->correlated) return true; /* (one value for the statement) */
    if (e->sub || e->kind == EX_SUBQUERY || e->kind == EX_EXISTS || e->win) return false;
    if (!sub_local(e->a) || !sub_local(e->b) || !sub_local(e->c)) return false;
    for (int i = 0; i < e->nargs; i++) {
        if (!sub_local(e->args[i])) return false;
    }
    return true;
}

/* The AND-terms of w. */
static void and_terms(Expr *w, Expr **out, int *n, int max) {
    if (w && w->kind == EX_BINARY && w->op == OP_AND) {
        and_terms(w->a, out, n, max);
        and_terms(w->b, out, n, max);
    } else if (w && *n < max) {
        out[(*n)++] = w;
    } else if (w) {
        *n = max + 1; /* (too many) */
    }
}

/* (select_int.h) */
Table *sub_table(const EvalCtx *ctx, const Select *sub, int i) {
    const FromItem *it = &sub->from[i];
    Db *db = ctx->db;
    if (it->sub || it->is_func || it->schema) return NULL;
    for (size_t c = 0; c < db->ctes.len; c++) {
        const char *name = ((const Cte *)db->ctes.items[c])->name;
        if (ascii_casecmp_n(name, strlen(name), it->name, strlen(it->name)) == 0) return NULL;
    }
    Table *t = catalog_find(&db->catalog, it->name);
    return !t || t->view_sql || t->fts || t->stream || t->origin || (it->stored && t->temp) ? NULL : t;
}

/* The stored table that a subquery reads alone, if it is in memory. */
static Table *only_table(const EvalCtx *ctx, const Select *sub) {
    Table *t = sub->nfrom == 1 ? sub_table(ctx, sub, 0) : NULL;
    return t && table_cold(t) ? NULL : t;
}

/* Lookups in an index of t beat hashing all its values while there are
 * no more of them. */
static size_t few_lookups(const Table *t) { return t->rows.len / 3; }

/* EXISTS (SELECT … FROM t WHERE t.col = outer), col indexed: a lookup per
 * outer row, while those are few beside t's rows. The two columns compare
 * without a conversion (their affinities are alike). */
static bool exists_by_index(const EvalCtx *ctx, const Select *sub, const Expr *in, const Expr *out, int coll) {
    if (coll || in->col < 0 || sub->xmany) return false;
    if (in->aff != out->aff && !(in->aff >= AFF_NUMERIC && out->aff >= AFF_NUMERIC)) return false;
    Table *t = only_table(ctx, sub);
    if (!t || in->col == t->ipk || !colidx_of(t, in->col)) return false;
    colidx_build_now(t, in->col);
    const uint32_t *pos;
    size_t n;
    return colidx_equal(t, in->col, v_int(0), ctx->arena, &pos, &n);
}

/* What a subquery read of tables in the file goes (cold.h); its values v
 * stay. since: Db.cold_uses before it ran. */
void sub_release(EvalCtx *ctx, uint64_t since, Value *v, size_t n) {
    Db *db = ctx->db;
    if (db->cold_uses == since) return;
    for (size_t i = 0; i < n; i++) v[i] = value_copy(ctx->arena, v[i]);
    cold_release(db, since);
}

/* (select_int.h) */
bool sub_from_alone(const Select *sub) {
    for (int i = 0; i < sub->nfrom; i++) {
        const FromItem *it = &sub->from[i];
        if (it->sub && it->sub->correlated) return false;
        for (int j = 0; j < it->nargs; j++) {
            if (!sub_local(it->args[j])) return false;
        }
    }
    return true;
}

bool sub_key(const EvalCtx *ctx, const Select *sub, SubKey *k) {
    enum { MAXT = 16 };
    Expr *t[MAXT];
    int nt = 0;
    *k = (SubKey){0};
    if (sub->compound || sub->next || sub->nfrom < 1 || sub->ngroup || sub->having || sub->nwin || sub->limit || sub->offset || sub->nctes || !sub->where || !sub_from_alone(sub)) return false;
    and_terms(sub->where, t, &nt, MAXT);
    if (nt > MAXT) return false;
    for (int i = 0; i < nt; i++) {
        if (sub_local(t[i])) {
            Expr *w = t[i];
            if (k->rest) {
                w = arena_alloc(ctx->arena, sizeof *w);
                *w = (Expr){.kind = EX_BINARY, .op = OP_AND, .a = k->rest, .b = t[i], .off = t[i]->off};
            }
            k->rest = w;
            continue;
        }
        const Expr *a = t[i]->a, *b = t[i]->b;
        if (k->in || t[i]->kind != EX_BINARY || t[i]->op != OP_EQ || a->kind != EX_COLUMN || b->kind != EX_COLUMN) return false;
        if (a->depth == 0 && b->depth == 1) k->in = a, k->out = b;
        else if (a->depth == 1 && b->depth == 0) k->in = b, k->out = a;
        else return false;
        k->coll = t[i]->coll;
    }
    return k->in != NULL;
}

Select *sub_without_key(const EvalCtx *ctx, const Select *sub, const SubKey *k) {
    Select *d = arena_alloc(ctx->arena, sizeof *d);
    *d = *sub;
    d->no_values = false;
    d->distinct = false;
    d->order = NULL;
    d->norder = 0;
    d->where = k->rest;
    d->correlated = d->cached = d->ran = false;
    d->res0 = NULL;
    d->res = NULL;
    d->nres = 0;
    d->cache = NULL;
    d->ncache = 0;
    d->xstate = -1;
    d->per_key = NULL;
    d->colset = NULL;
    d->lookup = NULL;
    d->ranges = NULL;
    return d;
}

bool sub_run_all(EvalCtx *ctx, Select *d, RowSink *sink, int64_t spent, int64_t *again) {
    enum { LEAST = 4000000, TIMES = 5 };
    Db *db = ctx->db;
    const int64_t was = db->give_up, end = pipeline_now() + (spent > LEAST ? spent : LEAST) * TIMES;
    if (!was || end < was) db->give_up = end;
    const bool ok = run_select(db, d, sink, sink->err, ctx);
    *again = !ok && pipeline_now() > db->give_up ? (spent > LEAST ? spent : LEAST) * TIMES * TIMES : 0;
    db->give_up = was;
    return ok && !d->correlated;
}

/* EXISTS (SELECT … FROM one source or a join WHERE inner = outer AND rest),
 * the outer side a column of the query one level up and rest local: the
 * inner values of the rows that pass rest, found once (a query of their
 * own), go into a hash set, and each outer row is a probe instead of a
 * query (SQLite: a bloom filter and an automatic index). Sets
 * sub->xstate; false when it does not apply or the values are not to be
 * had (the query is then run per row as before), or not yet (*later). */
static bool exists_plan(EvalCtx *ctx, Select *sub, uint32_t off, bool *later) {
    for (int i = 0; i < sub->ncols; i++) {
        if (!sub->cols[i].e || has_aggregate(sub->cols[i].e)) return false; /* (one row whatever WHERE says) */
    }
    SubKey k;
    if (!sub_key(ctx, sub, &k)) return false;
    const Expr *in = k.in, *out = k.out;
    if (!k.rest && exists_by_index(ctx, sub, in, out, k.coll)) {
        sub->xouter = out;
        sub->xinner = in;
        sub->xset = NULL;
        return true;
    }
    const Table *own = sub_table(ctx, sub, 0);
    const Table *changing = ((const Db *)ctx->db)->changing;
    bool looks_up = own && (in->col < 0 || in->col == own->ipk || colidx_of(own, in->col));
    size_t rows = !own ? 0 : table_cold(own) ? own->root_rows : own->rows.len;
    /* (ns a row: a table in the file passes by, or only an index of it) */
    int each = !own || !table_cold(own) ? 50 : !k.rest && in->col >= 0 && cold_cover_ready(ctx->db, own, in->col) ? 2 : 20;
    if (changing && (!own || own == changing)) return false;
    for (int i = 1; i < sub->nfrom; i++) { /* (a join: once for all rows of its tables) */
        const Table *t = sub_table(ctx, sub, i);
        if (changing && (!t || t == changing)) return false;
        rows += !t ? 0 : table_cold(t) ? t->root_rows : t->rows.len;
        each = 100;
        looks_up = true;
    }
    if (looks_up && rows > 4096 && sub->xagain < (int64_t)rows * each) sub->xagain = (int64_t)rows * each;
    if (sub->xspent < sub->xagain) {
        *later = true; /* (few outer rows may be all there are: as long as running it for each costs less than the values) */
        return false;
    }
    Select *d = sub_without_key(ctx, sub, &k);
    d->cols = arena_alloc(ctx->arena, sizeof *d->cols);
    d->cols[0] = (ResultCol){(Expr *)in, NULL, "k"};
    d->ncols = 1;
    d->any_order = true;
    d->as_set = 1;
    ListSink ls = {.max = 0, .one_col = true, .off = off};
    DbError scratch = {0};
    RowSink sink = {.begin = list_begin, .row = list_row, .ud = &ls, .err = &scratch};
    const uint64_t colds = ((Db *)ctx->db)->cold_uses;
    bool ok = sub_run_all(ctx, d, &sink, sub->xspent, &sub->xagain);
    *later = sub->xagain > 0;
    if (ok) sub_release(ctx, colds, ls.vals.items, ls.vals.len);
    Expr o = *out;
    o.depth = 0; /* (this context's own column) */
    if (ok) {
        sub->xouter = out;
        sub->xinner = in;
        sub->xcoll = k.coll;
        sub->xset = in_set_new(ctx, &o, in, ls.vals.items, ls.vals.len, sub->xcoll);
    }
    vec_free(&ls.vals);
    return ok;
}

/* x IN (SELECT col FROM t), all of an indexed column (or the rowid): the
 * table t whose index answers it, NULL: not so. */
enum { IN_FILE = 2 }; /* (Select.xstate) */

static Table *in_index_table(EvalCtx *ctx, const Expr *e) {
    Select *sub = e->sub;
    if (sub->xstate < 0 || sub->cached || sub->once || e->rown || sub->where || ((Db *)ctx->db)->dry) return NULL;
    if (sub->compound || sub->next || sub->ngroup || sub->having || sub->nwin || sub->limit || sub->offset || sub->nctes || sub->ncols != 1) return NULL;
    Table *t = sub->nfrom == 1 ? sub_table(ctx, sub, 0) : NULL;
    if (!sub->xstate) {
        sub->xstate = -1;
        if (!t || (table_cold(t) ? t->root_rows : t->rows.len) < ROWS_FROM(1024) || (!sub->ran && !check_unrun(ctx, (Expr *)e))) return NULL;
        const Expr *col = sub->res0;
        if (!col || col->kind != EX_COLUMN || col->depth || in_select_coll(e) != COLL_BINARY || narrow_converts(e->a, col->aff)) return NULL;
        sub->xinner = col;
        if (table_cold(t)) {
            sub->xstate = IN_FILE;
            return t;
        }
        if (col->col >= 0 && col->col != t->ipk && !colidx_of(t, col->col)) return NULL;
        if (col->col >= 0 && col->col != t->ipk) colidx_build_now(t, col->col);
        else if (!colidx_rowid_ordered(t)) return NULL;
        sub->xstate = 1;
    }
    return t && table_cold(t) == (sub->xstate == IN_FILE) ? t : NULL;
}

bool in_wants_index(EvalCtx *ctx, const Expr *e, size_t rows) {
    const Table *t = in_index_table(ctx, e);
    return t && e->sub->xstate != IN_FILE && e->sub->xlooked + rows <= few_lookups(t);
}

/* … a lookup per value x, while those are few beside t's rows. False: not so,
 * the values are to be had as usual. */
bool in_by_index(EvalCtx *ctx, const Expr *e, Value x, Value *out) {
    Select *sub = e->sub;
    Table *t = in_index_table(ctx, e);
    if (!t) return false;
    if (++sub->xlooked > (sub->xstate == IN_FILE ? t->root_rows / 512 : few_lookups(t))) {
        sub->xstate = -1;
        return false;
    }
    const Expr *col = sub->xinner;
    const bool rowid = col->col < 0 || col->col == t->ipk;
    const int ka = expr_affinity_of(e->a);
    const Value null = v_null();
    size_t n = 0, from, to;
    const uint32_t *pos;
    if (x.type == VT_NULL) {
        *out = v_null();
        return true;
    }
    if (rowid || col->aff >= AFF_NUMERIC) x = ka >= AFF_NUMERIC ? x : apply_affinity(ctx->arena, x, AFF_NUMERIC);
    else if (col->aff == AFF_TEXT && ka == -1) x = apply_affinity(ctx->arena, x, AFF_TEXT);
    if (sub->xstate == IN_FILE) {
        const int c = rowid ? -1 : col->col, has = cold_has_value(ctx->db, t, c, x), none = has ? 0 : cold_has_value(ctx->db, t, c, null);
        if (has < 0 || none < 0) sub->xstate = -1;
        else *out = none ? null : v_int(has ? !e->negated : e->negated);
        return sub->xstate > 0;
    }
    if (rowid) {
        if (!colidx_rowid_span(t, &x, false, &x, false, &from, &to)) return false;
        n = to - from;
    } else if (!colidx_equal(t, col->col, x, ctx->arena, &pos, &n)) {
        return false;
    }
    if (n) *out = v_int(!e->negated);
    else if (!rowid && colidx_equal(t, col->col, null, ctx->arena, &pos, &n) && n) *out = v_null();
    else *out = v_int(e->negated);
    return true;
}

static bool exists_by_set(EvalCtx *ctx, const Expr *e, const Value **vals, size_t *n) {
    static const Value one = {.type = VT_INT, .u.i = 1};
    Select *sub = e->sub;
    if (!sub->xstate) {
        bool later = false;
        const bool can = exists_plan(ctx, sub, e->off, &later);
        if (later) return false;
        sub->xstate = can ? 1 : -1;
    }
    if (sub->xstate < 0) return false;
    Expr o = *sub->xouter;
    o.depth = 0;
    Value v;
    if (!eval_quiet(ctx, &o, &v)) return false;
    *vals = &one;
    if (!sub->xset) { /* (exists_by_index) */
        Table *t = v.type == VT_NULL ? NULL : catalog_find(&((Db *)ctx->db)->catalog, sub->from[0].name);
        const uint32_t *pos;
        *n = 0;
        if (t && !colidx_equal(t, sub->xinner->col, v, ctx->arena, &pos, n)) return false;
        if (t && ++sub->xlooked > few_lookups(t)) sub->xmany = true, sub->xstate = 0; /* (hashed from now on) */
        return true;
    }
    *n = v.type != VT_NULL && in_set_has(ctx, sub->xset, &o, sub->xinner, v, sub->xcoll);
    return true;
}

/* A run of a subquery that is ready (select.c): in an arena whose memory
 * goes afterwards. */
typedef struct SubRun {
    const Select *sub; /* NULL: not such a run */
    Arena *a;
    ArenaMark m;
    size_t marks; /* json_marks_made */
} SubRun;

static SubRun run_begin(Db *db, const Select *sub) {
    SubRun r = {.a = &db->run_arena};
    if (!select_ready(sub)) return r;
    if (!r.a->head) arena_alloc(r.a, 16); /* (a block that stays) */
    r.sub = db->rerun = sub;
    r.m = arena_mark(r.a);
    r.marks = json_marks_made();
    return r;
}

static bool in_run(void *ud, const char *p) {
    const SubRun *r = ud;
    return arena_holds(r->a, r->m, p);
}

/* The values v stay. */
static void run_end(EvalCtx *ctx, SubRun *r, Value *v, size_t n) {
    if (!r->sub) return;
    const bool made = ready_makes_rows(r->sub);
    for (size_t i = 0; i < n; i++) {
        if ((v[i].type != VT_TEXT && v[i].type != VT_BLOB && v[i].type != VT_VECTOR) || (!made && !in_run(r, v[i].u.s))) continue;
        const bool json = json_is_marked(v[i]);
        v[i] = value_copy(ctx->arena, v[i]);
        if (json) json_mark(v[i].u.s);
    }
    if (made) ready_put_away(r->sub);
    json_marks_drop(r->marks, in_run, r);
    arena_release(r->a, r->m);
}

bool select_run(Db *db, Select *s, RowSink *sink, DbError *err, EvalCtx *outer) {
    EvalCtx ctx = {.arena = &db->stmt_arena};
    SubRun r = run_begin(db, s);
    const bool ok = run_select(db, s, sink, err, outer);
    run_end(&ctx, &r, NULL, 0);
    return ok;
}

/* EXISTS (SELECT DISTINCT … ORDER BY … LIMIT 1) asks for no less than
 * without all that. */
static void limit_of_none(const Expr *e) {
    Select *sub = e->sub;
    const Expr *n = sub->limit;
    if (e->kind != EX_EXISTS || sub->offset || sub->compound) return;
    if (n && (n->kind != EX_LITERAL || n->lit.type != VT_INT || n->lit.u.i < 1)) return;
    sub->limit = NULL;
    sub->distinct = false;
    sub->order_idle = sub->norder > 0;
}

/* e->sub is bound without being run: no rows, nothing cached (Db.dry). */
static bool bind_dry(EvalCtx *ctx, const Expr *e) {
    Db *db = ctx->db;
    const int want = e->kind == EX_EXISTS ? 0 : e->rown;
    ListSink ls = {.max = 1, .one_col = e->kind != EX_EXISTS && want == 0, .want = want, .setrow = e->setrow, .off = e->off};
    RowSink sink = {.begin = list_begin, .row = list_row, .ud = &ls, .err = ctx->err};
    limit_of_none(e);
    db->dry++;
    const bool ok = run_select(db, e->sub, &sink, ctx->err, ctx);
    db->dry--;
    vec_free(&ls.vals);
    return ok || !ctx->err->set;
}

/* Room for n values of e, an IN (SELECT …), until it is asked for its next
 * row: a list per row would fill the memory. */
static Value *for_now(EvalCtx *ctx, const Expr *e, size_t n) {
    Select *sub = e->sub;
    if (n > sub->out_cap) {
        sub->out_cap = n < 32 ? 32 : 2 * n;
        sub->out = arena_alloc_raw(ctx->arena, sizeof *sub->out * sub->out_cap);
    }
    memo_drop_last(sub);
    sub->out_run++; /* (a set of its values knows them by their place) */
    return sub->out;
}

/* e->sub with ctx as the enclosing query. Uncorrelated results are
 * computed once per statement. */
static bool subquery_values(EvalCtx *ctx, const Expr *e, size_t max, const Value **vals, size_t *n) {
    Select *sub = e->sub;
    /* (from the second row on: the first run bound it, and told whether it is correlated) */
    const bool held = sub->ran && sub->correlated && !((Db *)ctx->db)->dry && cold_held(ctx, sub);
    if (held && sub->ready && !e->rown && !e->setrow && (e->kind == EX_SUBQUERY || e->kind == EX_EXISTS)) {
        const int done = sub_lookup(ctx, e, vals, n);
        if (done) return done > 0;
    }
    if (!held && e->kind == EX_EXISTS && sub->ready && !sub->xstate && sub->xspent < sub->xagain) {
        const int done = sub_lookup(ctx, e, vals, n);
        if (done) return done > 0;
    }
    if (!held && e->kind == EX_EXISTS && sub->ran && sub->correlated && sub->xstate >= 0 && !((Db *)ctx->db)->dry &&
        exists_by_set(ctx, e, vals, n)) {
        return true;
    }
    if (sub->cached) {
        *vals = sub->cache;
        *n = sub->ncache;
        return true;
    }
    if (sub->once && sub->once->done && !((Db *)ctx->db)->dry) { /* (another row's copy ran) */
        if (!sub->ran && !bind_dry(ctx, e)) return false;
        *vals = sub->once->vals;
        *n = sub->once->n;
        return true;
    }
    if (!held && e->kind == EX_SUBQUERY && sub->ran && sub_groups_find(ctx, e, vals, n)) return true;
    if (!held && (e->kind == EX_SUBQUERY || (e->kind == EX_EXISTS && sub->xstate < 0)) && sub->ran && sub_ranges_find(ctx, e, vals, n)) return true;
    if (!held && sub->ready && !e->rown && !e->setrow && (e->kind == EX_SUBQUERY || (e->kind == EX_EXISTS && sub->xstate < 0))) {
        const int done = sub_lookup(ctx, e, vals, n);
        if (done) return done > 0;
    }
    if (sub->ran && memo_find(ctx, sub, vals, n)) return true;
    Value *set = e->kind == EX_IN && !max && !((Db *)ctx->db)->dry ? colset_values(ctx, e, n) : NULL;
    if (set) {
        *vals = sub->cache = set;
        sub->ncache = *n;
        sub->cached = true;
        if (sub->once) once_keep(sub->once, set, *n, 1);
        return true;
    }
    /* row values: a row subquery's or `(a, b) IN (SELECT …)`'s columns, rows one after another */
    const int want = e->kind == EX_EXISTS ? 0 : e->rown;
    ListSink ls = {.max = max, .one_col = e->kind != EX_EXISTS && want == 0, .want = want, .setrow = e->setrow, .off = e->off};
    RowSink sink = {.begin = list_begin, .row = list_row, .room = list_room, .ud = &ls, .err = ctx->err, .one = e->kind == EX_SUBQUERY, .few = max == 1 && !(sub->ran && sub->correlated), .ends = max == 1};
    const bool timed = (e->kind == EX_EXISTS && !sub->xstate) || (e->kind == EX_SUBQUERY && sub_groups_wait(sub)) || sub_ranges_wait(sub);
    const int64_t start = timed ? pipeline_now() : 0;
    const uint64_t colds = ((Db *)ctx->db)->cold_uses;
    sub->any_order = e->kind == EX_IN || e->kind == EX_EXISTS;
    if (!sub->as_set) sub->as_set = e->kind == EX_IN;
    sub->no_values = e->kind == EX_EXISTS;
    if (!sub->ran) limit_of_none(e);
    SubRun r = run_begin(ctx->db, sub);
    bool ok = run_select(ctx->db, sub, &sink, ctx->err, ctx);
    if (timed) {
        const int64_t took = pipeline_now() - start;
        sub->xspent += took < sub->xlong ? took : sub->xlong;
        if (took > sub->xlong) sub->xlong = took;
    }
    if (!ok && ctx->err->set) {
        run_end(ctx, &r, NULL, 0);
        vec_free(&ls.vals);
        return false;
    }
    const size_t rows = want > 1 ? ls.vals.len / (size_t)want : ls.vals.len;
    const bool passes = e->kind == EX_IN && sub->correlated && !((Db *)ctx->db)->dry && !memo_keeps(ctx, sub, rows);
    Value *copy = passes ? for_now(ctx, e, ls.vals.len + 1) : arena_alloc_raw(ctx->arena, sizeof(Value) * (ls.vals.len + 1));
    if (ls.vals.len) memcpy(copy, ls.vals.items, sizeof(Value) * ls.vals.len);
    run_end(ctx, &r, copy, ls.vals.len);
    sub_release(ctx, colds, copy, ls.vals.len);
    if (e->kind == EX_SUBQUERY) sub_groups_none(sub, copy, ls.vals.len);
    *vals = copy;
    *n = rows;
    if (e->kind == EX_IN && (sub->nvalues || sub->compound)) in_values_affinity(ctx, e, copy, *n);
    vec_free(&ls.vals);
    if (!sub->correlated && !((Db *)ctx->db)->dry) {
        sub->cached = true;
        sub->cache = copy;
        sub->ncache = *n;
        if (sub->once) once_keep(sub->once, copy, *n, want > 1 ? (size_t)want : 1);
    }
    memo_keep(ctx, sub, copy, *n);
    return true;
}

/* SubqueryFn for eval (what it gives is good until the statement ends). */
bool subquery_hook(EvalCtx *ctx, const Expr *e, size_t max, const Value **vals, size_t *n) {
    Arena *was = eval_keeping(ctx);
    const bool ok = subquery_values(ctx, e, max, vals, n);
    ctx->arena = was;
    return ok;
}

void eval_ctx_for(EvalCtx *ctx, Db *db, const SourceList *sl, DbError *err) {
    memset(ctx, 0, sizeof *ctx);
    ctx->arena = &db->stmt_arena;
    ctx->err = err;
    ctx->subquery = subquery_hook;
    ctx->db = db;
    ctx->scope = sl;
}

/* ---- subqueries that never ran ---- */

/* SQLite binds every subquery when the statement is prepared, so an
 * unknown name in one is an error even if no row ever needs its value.
 * Here subqueries bind when they first run; the ones that did not run are
 * run dry afterwards (Db.dry: no rows, nothing cached) to bind them. */
bool check_unrun(EvalCtx *ctx, Expr *e) {
    if (!e) return true;
    if (e->sub && !e->sub->ran && !bind_dry(ctx, e)) return false;
    if (!check_unrun(ctx, e->a) || !check_unrun(ctx, e->b) || !check_unrun(ctx, e->c)) return false;
    for (int i = 0; i < e->nargs; i++) {
        if (!check_unrun(ctx, e->args[i])) return false;
    }
    for (int i = 0; i < e->nagg_order; i++) {
        if (!check_unrun(ctx, e->agg_order[i].e)) return false;
    }
    if (e->win) {
        for (int i = 0; i < e->win->npart; i++) {
            if (!check_unrun(ctx, e->win->part[i])) return false;
        }
        for (int i = 0; i < e->win->norder; i++) {
            if (!check_unrun(ctx, e->win->order[i].e)) return false;
        }
    }
    return true;
}

/* check_unrun over every expression of one query (ctx: its context). */
bool check_unrun_select(EvalCtx *ctx, Select *s) {
    if (!s->subs) return true;
    const ResultCol *cols = s->shown ? s->shown : s->cols;
    for (int i = 0, n = s->shown ? s->nshown : s->ncols; i < n; i++) {
        if (cols[i].e->kind != EX_STAR && !check_unrun(ctx, cols[i].e)) return false;
    }
    if (!check_unrun(ctx, s->having)) return false;
    const bool was = s->agg_barred;
    bool groups = s->ngroup || s->having || s->outer_aggs;
    for (int i = 0; i < s->ncols && !groups; i++) groups = has_aggregate(s->cols[i].e);
    s->agg_barred = was || !groups; /* (ORDER BY alone does not make it an aggregate query) */
    bool ok = true;
    for (int i = 0; i < s->norder && ok; i++) ok = check_unrun(ctx, s->order[i].e);
    s->agg_barred = true;
    ok = ok && check_unrun(ctx, s->where);
    for (int i = 0; i < s->ngroup && ok; i++) ok = check_unrun(ctx, s->group[i]);
    for (int i = 0; i < s->nfrom && ok; i++) ok = check_unrun(ctx, s->from[i].on);
    s->agg_barred = was;
    return ok;
}

bool bind_unrun(EvalCtx *ctx) { return !ctx->sel || check_unrun_select(ctx, ctx->sel); }

/* ---- conditions with subqueries last ---- */

/* Does e hold a subquery that reads tables? (One without FROM costs
 * nothing, and may be part of a constant condition, tested first.) */
static bool holds_sub(const Expr *e) {
    if (!e) return false;
    if (e->sub && (e->sub->nfrom || e->sub->compound)) return true;
    if (holds_sub(e->a) || holds_sub(e->b) || holds_sub(e->c)) return true;
    for (int i = 0; i < e->nargs; i++) {
        if (holds_sub(e->args[i])) return true;
    }
    return false;
}


/* What a condition costs: 0 little, 1 a distance between vectors, or a text
 * made into one, 2 a subquery. */
static int weight(const Expr *e) {
    if (!e) return 0;
    if (holds_sub(e)) return 2;
    if (e->kind == EX_FUNC && e->name && e->nargs && (ascii_casecmp_n(e->name, 13 < strlen(e->name) ? 13 : strlen(e->name), "vec_distance_", 13) == 0 || ascii_casecmp_n(e->name, strlen(e->name), "embed", 5) == 0)) return 1;
    int most = weight(e->a) | weight(e->b) | weight(e->c);
    for (int i = 0; i < e->nargs; i++) most |= weight(e->args[i]);
    return most;
}

enum { SUBS_TERMS = 32 };

static bool and_list(Expr *w, Expr **out, int *n) {
    if (w->kind == EX_BINARY && w->op == OP_AND) return and_list(w->a, out, n) && and_list(w->b, out, n);
    if (*n == SUBS_TERMS) return false;
    out[(*n)++] = w;
    return true;
}

Expr *costly_last(Arena *a, Expr *where) {
    Expr *t[SUBS_TERMS];
    int n = 0;
    if (!where || where->kind != EX_BINARY || where->op != OP_AND || !and_list(where, t, &n)) return where;
    int cost[SUBS_TERMS];
    bool moved = false;
    for (int i = 0; i < n; i++) {
        cost[i] = weight(t[i]);
        moved = moved || (i && cost[i - 1] > cost[i]);
    }
    if (!moved) return where;
    Expr *all = NULL;
    for (int now = 0; now < 3; now++) {
        for (int i = 0; i < n; i++) {
            if (cost[i] != now) continue;
            if (!all) {
                all = t[i];
                continue;
            }
            Expr *both = arena_alloc(a, sizeof *both);
            *both = (Expr){.kind = EX_BINARY, .op = OP_AND, .off = where->off, .end = where->end, .a = all, .b = t[i]};
            all = both;
        }
    }
    return all;
}
