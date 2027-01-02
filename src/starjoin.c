/* A large table joined with others that have one row at most for each of its
 * rows, SELECT t.region, sum(s.amount) FROM sales s JOIN store t ON t.id =
 * s.store_id GROUP BY t.region: what the others add is a function of the row,
 * and the query one on the large table alone, with t.region as a lookup
 * (EX_LOOKUP) by store_id. So the ways of one table serve it: groups and sums
 * by the copies of columns, and the lookups' values have copies, too, which
 * stay for the next query (computed.c). A join of inner tables drops the rows
 * without a partner: `lookup of the rowid IS NOT NULL`.
 *
 * A subquery that finds one row by its key, (SELECT region FROM store WHERE id =
 * s.store_id), is a lookup in the same way, also where there is no join.
 *
 * The nearest rows of such a join (star_near: ORDER BY a distance LIMIT, or
 * min of one) are a search on the large table with the others' columns as a
 * filter on copies, once those pay: where the join's own ways take long, or
 * have taken long over the runs of a subquery.
 *
 * Where the loops would find few rows soon, they are left to it (loops_pay).
 *
 * For grouped queries and DISTINCT. The rows come in the order of the large table, which
 * is the outermost one of the join's loops, too (or the order does not show),
 * so sums of REALs, group_concat() and the like are what the loops give.
 * Memory: all of it lies in the query's arena; DimRef in a copy of an
 * expression is the copy's (computed.c). */
#include "aggregate.h"
#include "cold.h"
#include "colcache.h"
#include "ftshits.h"
#include "functions.h"
#include "astwalk.h"
#include "keyidx.h"
#include "narrow_int.h"
#include "select_int.h"
#include "vecscan.h"

#include <math.h>
#include <string.h>

enum { SOURCES = 8, MIN_STAR = ROWS_FROM(4096), LOOKUPS = 5, KEY_COLS = 64, SCANNED = 100 };

/* ---- lookups ---- */

static bool number_aff(int a) { return a == AFF_INTEGER || a == AFF_REAL || a == AFF_NUMERIC; }

static const TableKey *key_on(const Table *t, int col) {
    for (size_t i = 0; i < t->keys.len; i++) {
        const TableKey *k = &t->keys.items[i];
        if (k->n == 1 && k->cols[0] == col && !key_coll(t, k, 0)) return k;
    }
    return NULL;
}

/* The key on col, or the column as one, whose values were found different (own, *at: room for it). */
static const TableKey *key_by(const Table *t, int col, TableKey *own, int *at) {
    const TableKey *k = key_on(t, col);
    if (k) return k;
    *at = col;
    key_of_column(own, at);
    return own;
}

/* Has t no two rows with the same value in col, and are those compared with
 * a value of affinity aff as they are? (rows: of the large table) */
static bool one_each(Table *t, int col, int aff, size_t rows) {
    const Column *c = &t->cols[col];
    if (c->coll || t->ncols > KEY_COLS || c->no_aff || !(aff == AFF_TEXT ? c->aff == AFF_TEXT : number_aff(aff) && number_aff(c->aff))) return false;
    if (key_on(t, col)) return !rows_threaded || t->rows.len <= SCANNED;
    return t->rows.len <= rows / 2 && key_found(t, col);
}

static const Row *partner(const DimRef *d, Value v) {
    const Table *t = d->t;
    if (d->by < 0) {
        if (v.type == VT_REAL && v.u.r >= -9223372036854775808.0 && v.u.r < 9223372036854775808.0 && (double)(int64_t)v.u.r == v.u.r) v = v_int((int64_t)v.u.r);
        const long at = v.type == VT_INT ? rowid_position(t, v.u.i) : -1;
        return at < 0 ? NULL : t->rows.items[at];
    }
    if (v.type == VT_NULL) return NULL;
    Value vals[KEY_COLS];
    vals[d->by] = v;
    bool used = false;
    TableKey own;
    int at;
    const TableKey *k = key_by(t, d->by, &own, &at);
    const Row *r = rows_threaded ? NULL : key_find_still(t, k, vals, &used);
    for (size_t i = 0; i < t->rows.len && !used; i++) { /* (a table of a few rows) */
        if (keys_equal(t, t->rows.items[i]->vals, vals, k)) return t->rows.items[i];
    }
    return r;
}

/* The lookup for partner(), which several threads ask at once. (Those of a
 * table that others may write are the writer's: finds_one.) */
static void ready(Table *t, int by) {
    if (rows_threaded) return;
    bool used;
    size_t i = 0;
    while (i < t->rows.len && t->rows.items[i]->vals[by].type == VT_NULL) i++;
    if (i < t->rows.len && key_on(t, by)) key_find(t, key_on(t, by), t->rows.items[i]->vals, true, &used);
}

/* d->of on the row of d->t with this rowid. */
static bool value_there(EvalCtx *ctx, const DimRef *d, Value id, Value *out) {
    const long at = id.type == VT_INT ? rowid_position(d->t, id.u.i) : -1;
    *out = v_null();
    if (at < 0) return true;
    const Value *row = ctx->row;
    const int64_t rowid = ctx->rowid;
    memcpy(d->room, d->t->rows.items[at]->vals, sizeof *d->room * (size_t)d->t->ncols);
    d->room[d->t->ncols] = id; /* (as in the rows of a join: fts_match.c) */
    ctx->row = d->room;
    ctx->rowid = id.u.i;
    const bool ok = eval_expr(ctx, d->of, out);
    ctx->row = row;
    ctx->rowid = rowid;
    return ok;
}

bool dim_value(EvalCtx *ctx, const Expr *e, Value *out) {
    Value v;
    if (!eval_expr(ctx, e->a, &v)) return false;
    const DimRef *d = e->dim;
    if (d->hits) return hit_score(d->hits, v, out);
    if (d->of) return value_there(ctx, d, v, out);
    const Row *r = partner(d, v);
    *out = !r ? v_null() : d->col == d->t->ncols ? v_int(r->rowid) : r->vals[d->col];
    return true;
}

bool dim_same(const DimRef *x, const DimRef *y) { return x == y || (x && y && x->birth == y->birth && x->version == y->version && x->col == y->col && x->by == y->by && x->hits == y->hits && x->of == y->of); }

/* ---- the query as one on a single table ---- */

typedef struct Map {
    Arena *a;
    EvalCtx *ctx;
    const ExprList *wins;      /* the query's window functions, and theirs here */
    Expr **win;
    const SourceList *sl;
    int base;
    uint32_t known;            /* sources whose columns can be had */
    const Expr *key[SOURCES];  /* … by the value of this, on the large table's row */
    int by[SOURCES];           /* … in this column, -1: the rowid */
    const Expr *match[SOURCES]; /* a keyword search (ftshits.c): the MATCH on this fts5 table, … */
    const Hits *hits[SOURCES]; /* … and what it finds */
    const DimRef *made[LOOKUPS];
    int nmade, nsub;           /* (nsub: subqueries that became lookups) */
    bool fails;
} Map;

static Expr *mapped(Map *m, const Expr *e);

/* Column col of t's row whose column by (-1: rowid) is key; in the place of
 * the column as. */
static Expr *lookup_in(Map *m, Table *t, int by, const Expr *key, int col, const Expr *as) {
    if (col < 0 || col == t->ipk) col = t->ncols;
    if (col < t->ncols && t->cols[col].vec_dims > 0) m->fails = true;
    const DimRef want = {.t = t, .birth = t->birth, .version = t->version, .col = col, .by = by};
    int i = 0;
    while (i < m->nmade && !dim_same(m->made[i], &want)) i++;
    if (i == LOOKUPS) m->fails = true;
    if (m->fails) return NULL;
    if (i == m->nmade) {
        DimRef *d = arena_alloc(m->a, sizeof *d);
        *d = want;
        m->made[m->nmade++] = d;
    }
    Expr *o = arena_alloc(m->a, sizeof *o);
    *o = (Expr){.kind = EX_LOOKUP, .a = (Expr *)key, .dim = m->made[i], .aff = AFF_INTEGER, .bound = true};
    if (as) o->off = as->off, o->end = as->end, o->name = as->name, o->table = as->table, o->aff = as->aff, o->coll = as->coll, o->has_coll = as->has_coll;
    return o;
}

static Expr *lookup(Map *m, int s, int col, const Expr *as) {
    Expr *o = lookup_in(m, m->sl->src[s].t, m->by[s], m->key[s], col, as);
    if (o && as) o->of_row = true; /* (name IN (SELECT …) goes by its collation, as by the column's) */
    return o;
}

/* e, which reads source d, an fts5 table, alone: the rank of its row in the
 * keyword search, or its value on that row (a column, snippet()). */
static Expr *mapped_hit(Map *m, int d, const Expr *e) {
    const Source *s = &m->sl->src[d];
    if (d == m->sl->n || !m->hits[d]) return m->fails = true, NULL;
    DimRef *of = arena_alloc(m->a, sizeof *of);
    *of = (DimRef){.t = s->t, .birth = s->t->birth, .version = s->t->version, .by = -1};
    if (e->kind == EX_FTS_AUX && (e->fts_fn == FTS_FN_BM25 || e->fts_fn == FTS_FN_RANK)) {
        of->hits = hits_scores(m->hits[d], e);
        m->fails = m->fails || !of->hits;
    } else {
        for (int i = 1; i < e->nargs; i++) m->fails = m->fails || !e->args[i]->konst;
        of->of = access_rebased(m->a, e, s);
        of->room = arena_alloc(m->a, sizeof *of->room * (size_t)(s->t->ncols + 1));
    }
    if (m->fails) return NULL;
    Expr *o = arena_alloc(m->a, sizeof *o);
    *o = (Expr){.kind = EX_LOOKUP, .a = (Expr *)m->key[d], .dim = of, .aff = expr_affinity_of(e), .coll = e->coll, .has_coll = e->has_coll, .bound = true, .off = e->off, .end = e->end, .name = e->name, .table = e->table};
    return o;
}

static int search_of(const Map *m, const Expr *aux) {
    int d = 0;
    while (d < m->sl->n && aux->fts_slot != &m->sl->src[d].match) d++;
    return d;
}

static Expr *mapped_column(Map *m, const Expr *e) {
    if (e->depth) { /* (of a query around this one: the same for all rows) */
        Expr *o = arena_alloc(m->a, sizeof *o);
        *o = *e;
        return o;
    }
    const int s = access_src_of_col(m->sl, e->col);
    if (s < 0 || !(m->known >> s & 1)) return m->fails = true, NULL;
    const Table *t = m->sl->src[s].t;
    const int c = access_level_col(m->sl, s, e);
    if (s != m->base && t->fts) return c == t->ncols ? (Expr *)m->key[s] : mapped_hit(m, s, e);
    if (s != m->base) return lookup(m, s, c, e);
    Expr *o = arena_alloc(m->a, sizeof *o);
    *o = *e;
    o->col = c == t->ncols ? -1 : c;
    o->star = c == t->ncols ? -1 : c + 1; /* (GROUP BY and HAVING are bound again: to this one) */
    o->star_src = o->star_depth = o->star_out = 0;
    o->as = NULL;
    return o;
}

/* A subquery that has one answer for all rows is what it was. */
static bool one_answer(const Map *m, const Expr *e) {
    DbError *saved = m->ctx->err, scratch = {0};
    m->ctx->err = &scratch;
    const bool ran = (e->kind == EX_SUBQUERY || e->kind == EX_EXISTS || e->kind == EX_IN) && !e->rown && (e->sub->ran || check_unrun(m->ctx, (Expr *)e));
    m->ctx->err = saved;
    return ran && !e->sub->correlated && !e->sub->no_memo;
}

static Expr *node(Map *m, Expr e, const Expr *at) {
    Expr *o = arena_alloc(m->a, sizeof *o);
    *o = e;
    o->off = at->off;
    o->end = at->end;
    return o;
}

static bool ordinary(const Source *s) {
    const Table *t = s->t;
    return !s->lateral && !s->using_k && !t->stream && !t->gen && !t->fts && !t->origin && !t->partial && !t->auto_index && !t->unsorted;
}

/* An fts5 table, whose MATCH may stand for it (ftshits.c). */
static bool searched(const Source *s) {
    const Table *t = s->t;
    return t->fts && !s->lateral && !s->using_k && !t->stream && !t->gen && !t->origin && !t->partial;
}

/* e of the subquery q, as an expression of the query around it: q's columns
 * are lookups by key (NULL: it has none), the outer ones that query's. */
static Expr *outward(Map *m, const SubOneRow *q, const Expr *key, const Expr *e) {
    if (!e || m->fails) return NULL;
    Expr *o = arena_alloc(m->a, sizeof *o);
    *o = *e;
    if (e->kind == EX_COLUMN) {
        if (!e->depth) return key ? lookup_in(m, q->t, q->by, key, e->col, e) : (m->fails = true, NULL);
        o->depth--;
        return mapped_column(m, o);
    }
    if (e->sub || !early_plain(e)) return m->fails = true, NULL;
    if (e->cache) o->cache = &o->cache_store;
    if (e->in) o->in = arena_alloc(m->a, sizeof *o->in);
    o->a = outward(m, q, key, e->a);
    o->b = outward(m, q, key, e->b);
    o->c = outward(m, q, key, e->c);
    if (e->nargs) o->args = arena_alloc(m->a, sizeof *o->args * (size_t)e->nargs);
    for (int i = 0; i < e->nargs; i++) o->args[i] = outward(m, q, key, e->args[i]);
    return o;
}

/* (SELECT region FROM store WHERE id = s.store_id), or EXISTS: a lookup, too.
 * NULL: it is no such subquery. */
static Expr *mapped_sub(Map *m, const Expr *e) {
    DbError scratch = {0};
    EvalCtx in = *m->ctx;
    in.err = &scratch;
    if ((e->kind != EX_SUBQUERY && e->kind != EX_EXISTS) || e->rown || (!e->sub->ran && !check_unrun(&in, (Expr *)e)) || !e->sub->correlated) return NULL;
    if (!select_ready(e->sub)) { /* its first run, for a row of NULLs, tells what it is */
        Value v;
        in.row = arena_alloc(m->a, sizeof(Value) * (size_t)(m->sl->width + 1));
        in.rowid = 0;
        if (!eval_expr(&in, e, &v)) return NULL;
    }
    SubOneRow q;
    if (!sub_one_row(m->ctx, e, m->sl->src[m->base].t->rows.len / 2, &q) || !ordinary(q.src)) return NULL;
    const int aff = expr_affinity_of(q.key);
    if (!early_plain(q.key) || early_may_fail(q.key, NULL) || expr_collation(q.key)) return NULL;
    if (q.by < 0 ? !number_aff(aff) : !one_each(q.t, q.by, aff, m->sl->src[m->base].t->rows.len)) return NULL;
    const Expr *key = outward(m, &q, NULL, q.key);
    if (m->fails) return NULL;
    if (q.by >= 0) ready(q.t, q.by);
    m->nsub++;
    if (e->kind == EX_SUBQUERY && !q.nrest && q.res->kind == EX_COLUMN && !q.res->depth) {
        Expr *o = lookup_in(m, q.t, q.by, key, q.res->col, q.res);
        if (o) o->off = e->off, o->end = e->end, o->coll = e->coll, o->has_coll = e->has_coll;
        return o;
    }
    /* CASE WHEN there is a row AND the rest of WHERE THEN the value (EXISTS: 1 ELSE 0) END */
    Expr *found = node(m, (Expr){.kind = EX_LITERAL, .lit = v_null(), .konst = true}, e);
    found = node(m, (Expr){.kind = EX_BINARY, .op = OP_ISNOT, .a = lookup_in(m, q.t, q.by, key, q.t->ncols, NULL), .b = found}, e);
    for (int i = 0; i < q.nrest; i++) found = node(m, (Expr){.kind = EX_BINARY, .op = OP_AND, .a = found, .b = outward(m, &q, key, q.rest[i])}, e);
    Expr **arm = arena_alloc(m->a, sizeof *arm * 2);
    arm[0] = found;
    arm[1] = e->kind == EX_EXISTS ? node(m, (Expr){.kind = EX_LITERAL, .lit = v_int(1), .konst = true}, e) : outward(m, &q, key, q.res);
    Expr *no = e->kind == EX_EXISTS ? node(m, (Expr){.kind = EX_LITERAL, .lit = v_int(0), .konst = true}, e) : NULL;
    return m->fails ? NULL : node(m, (Expr){.kind = EX_CASE, .args = arm, .nargs = 2, .b = no, .coll = e->coll, .has_coll = e->has_coll}, e);
}

static WindowSpec *mapped_window(Map *m, const WindowSpec *w) {
    WindowSpec *o = arena_alloc(m->a, sizeof *o);
    *o = *w;
    o->part = arena_alloc(m->a, sizeof *o->part * (size_t)(w->npart + 1));
    for (int i = 0; i < w->npart; i++) o->part[i] = mapped(m, w->part[i]);
    o->order = arena_alloc(m->a, sizeof *o->order * (size_t)(w->norder + 1));
    for (int i = 0; i < w->norder; i++) {
        o->order[i] = w->order[i];
        o->order[i].e = mapped(m, w->order[i].e);
    }
    o->fstart_n = mapped(m, w->fstart_n);
    o->fend_n = mapped(m, w->fend_n);
    return o;
}

static Expr *mapped(Map *m, const Expr *e) {
    if (!e || m->fails) return NULL;
    if (e->kind == EX_COLUMN) return mapped_column(m, e);
    if (e->sub && !one_answer(m, e)) {
        Expr *o = mapped_sub(m, e);
        m->fails = m->fails || !o;
        return o;
    }
    if (e->kind == EX_FTS_AUX) return mapped_hit(m, search_of(m, e), e);
    if (e->kind == EX_MATCH || e->kind == EX_STAR || (e->kind == EX_FUNC && e->fdef && e->fdef->nondet)) return m->fails = true, NULL;
    Expr *o = arena_alloc(m->a, sizeof *o);
    *o = *e;
    if (e->cache) o->cache = &o->cache_store;
    if (e->in) o->in = arena_alloc(m->a, sizeof *o->in);
    o->a = mapped(m, e->a);
    o->b = mapped(m, e->b);
    o->c = mapped(m, e->c);
    if (e->nargs) o->args = arena_alloc(m->a, sizeof *o->args * (size_t)e->nargs);
    for (int i = 0; i < e->nargs; i++) o->args[i] = mapped(m, e->args[i]);
    if (e->win) o->win = mapped_window(m, e->win);
    for (size_t i = 0; e->win && i < m->wins->len; i++) {
        if (m->wins->items[i] == e) m->win[i] = o;
    }
    if (e->nagg_order) o->agg_order = arena_alloc(m->a, sizeof *o->agg_order * (size_t)e->nagg_order);
    for (int i = 0; i < e->nagg_order; i++) {
        o->agg_order[i] = e->agg_order[i];
        o->agg_order[i].e = mapped(m, e->agg_order[i].e);
    }
    return o;
}

/* Does the term w (of item from) find the one row of source s, by columns
 * that are known? */
static bool finds_one(const Scan *sc, Map *m, int s, const Expr *w, int from) {
    const Table *t = m->sl->src[s].t;
    if (w->kind != EX_BINARY || w->op != OP_EQ || w->rown || w->coll || (sc->fills[s] ? from != s : sc->fills[from])) return false;
    for (int side = 0; side < 2; side++) {
        const Expr *key = side ? w->a : w->b, *own = side ? w->b : w->a;
        const int c = access_level_col(m->sl, s, own);
        if (c < 0 || key->konst || expr_collation(key)) continue;
        if (t->fts) { /* (the rowids of a keyword search are the large table's) */
            const Table *base = m->sl->src[m->base].t;
            const int id = access_level_col(m->sl, m->base, key);
            if (c != t->ncols || key->kind != EX_COLUMN || id < 0 || (id != base->ncols && id != base->ipk)) continue;
            m->key[s] = mapped(m, key);
            m->known |= 1u << s;
            return !m->fails;
        }
        const uint32_t reads = access_reads(m->sl, key);
        if (!reads || (reads & ~m->known) || !early_plain(key) || early_may_fail(key, NULL)) continue;
        const int aff = expr_affinity_of(key);
        const bool rowid = c == t->ncols || c == t->ipk;
        if (rowid ? !number_aff(aff) : !one_each(m->sl->src[s].t, c, aff, table_rows(m->sl->src[m->base].t))) continue;
        m->key[s] = mapped(m, key);
        m->by[s] = rowid ? -1 : c;
        if (!rowid) ready(m->sl->src[s].t, c);
        m->known |= 1u << s;
        return !m->fails;
    }
    return false;
}

/* The table that all others hang on: the outermost one, or the largest if the
 * order of the rows does not show (or only in ties of so many rows: covering.c). */
static int large_one(const Scan *sc) {
    const SourceList *sl = sc->sl;
    int s = sc->ord ? sc->ord[0] : 0;
    const bool free = own_order_free(sc);
    for (int i = 0; i < sl->n && sl->src[s].t->fts; i++) { /* (a keyword search is read in the order of the rowids, too) */
        if (!sl->src[i].t->fts) s = i;
    }
    for (int i = 0; i < sl->n && (free || sc->sorts); i++) {
        if (!sc->fills[i] && !sl->src[i].t->fts && (free || sl->src[i].t->rows.len > LARGE_TABLE_ROWS) && sl->src[i].t->rows.len > sl->src[s].t->rows.len) s = i;
    }
    return s;
}

static Expr *also(Arena *a, Expr *x, Expr *y) {
    if (!x || !y) return x ? x : y;
    Expr *e = arena_alloc(a, sizeof *e);
    *e = (Expr){.kind = EX_BINARY, .op = OP_AND, .a = x, .b = y, .off = x->off};
    return e;
}

/* Is any of the tables large, and none still in the file? (Asked before a scan
 * is planned for star_begin alone.) */
bool star_likely(const SourceList *sl) {
    bool large = false;
    for (int i = 0; i < sl->n; i++) {
        if (searched(&sl->src[i])) continue;
        if (!ordinary(&sl->src[i])) return false;
        large = large || sl->src[i].t->rows.len >= MIN_STAR;
    }
    return large && sl->n > 1;
}

/* s on table k of m's alone, where the rows have to pass `where`; order: that
 * in which the groups show. */
static struct Star *made(Map *m, const Select *s, const FromItem *item, const ResultCol *rcs, int ncols, const int *ref, Expr *where, const GroupOrder *order) {
    Arena *a = m->a;
    const Source *base = &m->sl->src[m->base];
    Select *t = arena_alloc(a, sizeof *t);
    *t = *s;
    t->where = where;
    struct Star *st = arena_alloc(a, sizeof *st);
    st->rcs = arena_alloc(a, sizeof *st->rcs * (size_t)(ncols + 1));
    const Expr **res = arena_alloc(a, sizeof *res * (size_t)(ncols + 1));
    for (int i = 0; i < ncols; i++) {
        st->rcs[i] = rcs[i];
        res[i] = st->rcs[i].e = mapped(m, rcs[i].e);
    }
    t->group = arena_alloc(a, sizeof *t->group * (size_t)(s->ngroup + 1));
    for (int i = 0; i < s->ngroup; i++) t->group[i] = mapped(m, s->group[i]);
    t->having = mapped(m, s->having);
    t->order = arena_alloc(a, sizeof *t->order * (size_t)(s->norder + 1));
    for (int i = 0; i < s->norder; i++) {
        t->order[i] = s->order[i];
        t->order[i].e = ref[i] >= 0 ? st->rcs[ref[i]].e : mapped(m, s->order[i].e);
    }
    for (size_t i = 0; i < m->wins->len; i++) m->fails = m->fails || !m->win[i];
    if (m->fails) return NULL;
    t->res = res;
    t->res0 = ncols ? res[0] : NULL;
    t->nres = ncols;
    if (base->t->origin) t->cols = st->rcs, t->ncols = ncols; /* (cold_columns_used) */
    t->from = arena_alloc(a, sizeof *t->from);
    *t->from = *item;
    t->from->join = JOIN_INNER;
    t->from->on = NULL;
    t->nfrom = 1;
    t->next = NULL;
    t->plan = NULL;
    t->colset = NULL;
    t->by_row = false;
    t->order_ref = NULL;
    t->of_star = true;
    t->star_groups = order;
    Source *src = arena_alloc(a, sizeof *src);
    *src = *base;
    src->base = 0;
    st->wins = (ExprList){.items = m->win, .len = m->wins->len, .cap = m->wins->len};
    st->s = t;
    st->sl = (SourceList){.src = src, .n = 1, .width = base->t->ncols + 1};
    st->ctx = *m->ctx;
    st->ctx.scope = &st->sl;
    st->ctx.sel = t;
    return st;
}

/* Does each row need the answer of a subquery of e? */
static bool asks(const Expr *e) {
    if (!e) return false;
    if (e->kind == EX_SUBQUERY && (!e->sub->ran || e->sub->correlated)) return true;
    if (asks(e->a) || asks(e->b) || asks(e->c)) return true;
    for (int i = 0; i < e->nargs; i++) {
        if (asks(e->args[i])) return true;
    }
    return false;
}

bool star_sorts(const Scan *sc, const Expr *e) {
    int large = 0;
    for (int i = 0; i < sc->sl->n; i++) {
        if (sc->sl->src[i].t->rows.len > sc->sl->src[large].t->rows.len) large = i;
    }
    return sc->sl->n > 1 && (access_reads(sc->sl, e) & ~(1u << large));
}

struct Star *star_alone(const Select *s, const SourceList *sl, EvalCtx *ctx, const ResultCol *rcs, int ncols, const int *ref, const ExprList *wins, const ExprList *calls) {
    const Db *db = ctx->db;
    if (!s->subs || sl->n != 1 || s->of_star || s->correlated || s->outer_aggs || !colcache_on() || !db || db->plan || db->dry || !ordinary(&sl->src[0]) || sl->src[0].t->rows.len < MIN_STAR) return NULL;
    bool ask = asks(s->where);
    for (int i = 0; i < s->ngroup && !ask; i++) ask = asks(s->group[i]);
    for (size_t i = 0; calls && i < calls->len && !ask; i++) ask = asks(calls->items[i]);
    for (int i = 0; i < ncols && !calls && s->distinct && !ask; i++) ask = asks(rcs[i].e);
    for (int i = 0; i < s->norder && !calls && !ask; i++) ask = asks(ref[i] >= 0 ? rcs[ref[i]].e : s->order[i].e);
    if (!ask) return NULL;
    Map m = {.a = ctx->arena, .ctx = ctx, .wins = wins, .win = arena_alloc(ctx->arena, sizeof(Expr *) * (wins->len + 1)), .sl = sl, .known = 1};
    Expr *where = mapped(&m, s->where);
    if (m.fails) return NULL;
    Scan one;
    scan_init(&one, sl, s->from, ctx);
    struct Star *star = made(&m, s, s->from, rcs, ncols, ref, where, access_row_order(&one, s->where).groups);
    return m.nmade ? star : NULL; /* (else its subqueries are of one answer: as it was) */
}

/* A star's scan reads all rows of its large table k: do the loops find the
 * few that the conditions on the others leave sooner? */
static bool loops_pay(Scan *sc, Select *s, int k, const struct Star *star) {
    enum { SCAN_NS = 3, NEAR_NS = 8, ROW_NS = 100 }; /* a row that is tested by the copies, and then by its distance; one that the loops join */
    double rows = 0, own = 0;
    const double ns = own_least(sc->ctx, s, sc->sl, k, &rows, &own);
    EvalCtx ctx = star->ctx;
    const bool near = near_capped(&ctx, &star->sl.src[0], star->s->where);
    if (!(ns + rows * ROW_NS < (double)sc->sl->src[k].t->rows.len * (near ? NEAR_NS : SCAN_NS))) return false;
    s->no_star = s->correlated;
    return true;
}

struct Star *star_begin(Scan *sc, Select *s, const ResultCol *rcs, int ncols, const int *ref, const ExprList *wins) {
    if (((const Db *)sc->ctx->db)->dry) return NULL; /* (nothing is read, and another thread may be reading the tables in) */
    const int k = large_one(sc);
    if (!star_likely(sc->sl) || sc->sl->src[k].t->rows.len < MIN_STAR || s->no_star) return NULL;
    struct Star *star = star_of(sc, k, 0, s, rcs, ncols, ref, wins);
    bool search = false;
    for (int i = 0; i < sc->sl->n; i++) search = search || sc->sl->src[i].t->fts;
    return star && (search || !loops_pay(sc, s, k, star)) ? star : NULL; /* (searches: has compared them) */
}

/* Is w true for no row that has no partner in source d? */
static bool asks_partner(const SourceList *sl, const Expr *w, int d) {
    const bool cmp = w->kind == EX_BINARY && (w->op == OP_EQ || w->op == OP_NE || (w->op >= OP_LT && w->op <= OP_GE));
    if (!cmp && !((w->kind == EX_IN || w->kind == EX_LIKE || w->kind == EX_BETWEEN) && !w->negated)) return false;
    if (w->rown) return false;
    return access_level_col(sl, d, w->a) >= 0 || (cmp && access_level_col(sl, d, w->b) >= 0);
}

/* The keyword searches among the sources: what each finds, as a condition on
 * the large table's rows. False: a table has none, or it finds few rows: the
 * loops are at them soon, or the search for the nearest rows that tests each
 * takes less (other_ns; 0: the loops). */
static bool searches(Scan *sc, const Select *s, Map *m, double other_ns, Expr **where) {
    enum { HIT_NS = 200, SCAN_NS = 3, LIST_NS = 25 }; /* one that the loops join and score; a row of the large table; a hit that is listed */
    const SourceList *sl = m->sl;
    Table *base = sl->src[m->base].t;
    const double all = (double)base->rows.len * SCAN_NS;
    const Expr *w;
    int from;
    for (int i = 0; access_term(sc, i, &w, &from); i++) {
        if (w->kind != EX_MATCH) continue;
        const int d = access_src_of_col(sl, w->a->col);
        if (d < 0 || m->match[d] || sc->fills[from]) return false;
        m->match[d] = w;
    }
    double listed = 0;
    for (int d = 0; d < sl->n; d++) {
        if (m->match[d]) listed += fts_rows_about(sc->ctx, m->match[d]) * LIST_NS;
    }
    if (other_ns <= 0) {
        other_ns = INFINITY;
        for (int i = 0; access_term(sc, i, &w, &from); i++) { /* (id IN (SELECT …) of few: how many shows once it has run, as it will) */
            const Value *vals;
            if (w->kind != EX_IN || !w->sub || w->negated || w->rown || sc->fills[from] || !one_answer(m, w)) continue;
            const int c = access_level_col(sl, m->base, w->a);
            if (c >= 0 && (c == base->ncols || c == base->ipk)) other_ns = fmin(other_ns, (double)narrow_set(sc->ctx, w, &vals) * HIT_NS);
        }
        if (other_ns >= all + listed) { /* (the loops may begin elsewhere, or find few rows for other reasons) */
            double rows = 0, own = 0;
            const double ns = own_least(sc->ctx, s, sl, m->base, &rows, &own);
            if (!isinf(ns)) other_ns = fmin(other_ns, ns + rows * HIT_NS);
        }
    }
    if (other_ns < all + listed) return false;
    for (int d = 0; d < sl->n; d++) {
        if (!sl->src[d].t->fts) continue;
        const Hits *h = m->hits[d] = m->match[d] ? hits_of(sc, d, base) : NULL;
        if (!h || fmin(other_ns, (double)h->n * HIT_NS) < (double)h->n * LIST_NS + all) return false;
        Expr *in = hits_in(h, (Expr *)m->key[d]);
        if (!in) return false;
        *where = also(m->a, *where, in);
    }
    return true;
}

/* … or the rows of one in the file that its conditions let through (or, of the one that the others are lookups for, none yet). */
static bool from_file(const Scan *sc, int k) {
    const Source *s = &sc->sl->src[k];
    const Table *t = s->t;
    return sc->star_src && t->origin && !t->matched && !t->replaced && !t->origin->part && !t->stream && !t->unsorted && !s->lateral && !s->using_k && !s->flat;
}

int star_in_file(Scan *sc, const Select *s, const ResultCol *rcs, int ncols, const int *ref, const ExprList *wins, const ExprList *calls, const AggKind *kinds) {
    const SourceList *sl = sc->sl;
    Db *db = sc->ctx->db;
    int k = 0;
    uint64_t others = 0;
    if (sl->n < 2 || !db || db->plan || db->dry || sc->rj || sc->lead || s->correlated || s->no_star) return 0;
    for (int i = 1; i < sl->n; i++) {
        if (table_rows(sl->src[i].t) > table_rows(sl->src[k].t)) k = i;
    }
    for (int i = 0; i < sl->n; i++) others += i == k ? 0 : table_rows(sl->src[i].t);
    const Table *t = sl->src[k].t;
    sc->star_src = k + 1;
    if (!from_file(sc, k) || t->cold_work || !cold_stream_pays(db, t->origin) || others > t->origin->root_rows) return sc->star_src = 0;
    access_terms(sc, s->where);
    const bool can = star_of(sc, k, 0, s, rcs, ncols, ref, wins) || (!wins->len && join_groups_in_file(sc, s, calls->items, kinds, (int)calls->len));
    return sc->star_src = can ? k + 1 : 0;
}

struct Star *star_of(Scan *sc, int k, double near_ns, const Select *s, const ResultCol *rcs, int ncols, const int *ref, const ExprList *wins) {
    const SourceList *sl = sc->sl;
    const Db *db = sc->ctx->db;
    if (sl->n < 2 || sl->n > SOURCES || sc->rj || sc->first || sc->failed || sc->done || !sc->terms || !colcache_on() || s->outer_aggs ||
        !db || db->plan || db->dry || sc->keyed || (sc->outer && sc->outer->narrowed && !sc->outer->sl->src[0].t->fts)) return NULL;
    const Table *large = sl->src[k].t;
    if (table_rows(large) < MIN_STAR || large->fts || sc->fills[k]) return NULL;
    bool search = false;
    for (int i = 0; i < sl->n; i++) {
        const bool fts = searched(&sl->src[i]) && !sc->fills[i];
        if ((!fts && !ordinary(&sl->src[i]) && !from_file(sc, i)) || table_rows(sl->src[i].t) > table_rows(large)) return NULL;
        search = search || fts;
    }
    if (search && (s->correlated || large->origin)) return NULL; /* (found anew in each run; its hits are known by the large table's rows) */
    Arena *a = sc->ctx->arena;
    Map m = {.a = a, .ctx = sc->ctx, .wins = wins, .win = arena_alloc(a, sizeof(Expr *) * (wins->len + 1)), .sl = sl, .base = k, .known = 1u << k};
    const Expr *w, *used[SOURCES] = {0};
    int from;
    for (bool more = true; more;) {
        more = false;
        for (int i = 0; access_term(sc, i, &w, &from); i++) {
            for (int d = 0; d < sl->n; d++) {
                if ((m.known >> d & 1) || !finds_one(sc, &m, d, w, from)) continue;
                used[d] = w;
                more = true;
            }
        }
        if (m.fails) return NULL;
    }
    if (m.known != (1u << sl->n) - 1 || (near_ns <= 0 && !search && !large->origin && own_share(sc, k) < 0.25)) return NULL; /* (few rows: the loops do) */
    Expr *where = NULL;
    if (search && !searches(sc, s, &m, near_ns, &where)) return NULL;
    uint32_t there = 0; /* (tables whose row a condition asks for) */
    for (int i = 0; access_term(sc, i, &w, &from); i++) {
        bool done = false;
        for (int d = 0; d < sl->n; d++) done = done || used[d] == w || m.match[d] == w;
        if (done) continue;
        if (sc->fills[from]) return NULL; /* (a partner that has to pass more than the equality) */
        where = also(a, where, mapped(&m, w));
        for (int d = 0; d < sl->n; d++) there |= asks_partner(sl, w, d) ? 1u << d : 0;
    }
    for (int d = 0; d < sl->n; d++) {
        if (d == k || sc->fills[d] || (there >> d & 1) || m.match[d]) continue;
        Expr *is = arena_alloc(a, sizeof *is), *null = arena_alloc(a, sizeof *null);
        *null = (Expr){.kind = EX_LITERAL, .lit = v_null(), .konst = true};
        *is = (Expr){.kind = EX_BINARY, .op = OP_ISNOT, .a = lookup(&m, d, sl->src[d].t->ncols, NULL), .b = null};
        where = also(a, where, is);
    }
    return made(&m, s, &sc->items[k], rcs, ncols, ref, where, sc->groups);
}

/* Is the search on the star's table worth it? It is once the columns of the
 * others in WHERE have copies, which are made when the runs of s, or
 * statements like it, have spent as much; the other way takes about ns. */
static bool near_pays(const struct Star *star, const Select *s, double ns) {
    enum { COPY_NS = 20, TEST_NS = 100 }; /* a row's value put into a copy, on all cores; worked out for a test */
    static _Thread_local struct {
        const Db *db;
        const Select *s;
        uint64_t run;
        double ns;
    } spent;
    const Table *t = star->sl.src[0].t;
    const Db *db = star->ctx.db;
    const Expr *w = star->s->where;
    EvalCtx ctx = star->ctx;
    NumTerm nt[8];
    bool all;
    if (!w) return true;
    colcache_terms(&ctx, w, t, 0, nt, 8, &all);
    if (all) return true;
    if (spent.db != db || spent.s != s || spent.run != db->runs) {
        spent.db = db;
        spent.s = s;
        spent.run = db->runs;
        spent.ns = 0;
    }
    spent.ns += ns;
    const double n = (double)t->rows.len;
    colcache_terms(&ctx, w, t, spent.ns > COPY_NS * n ? t->rows.len : (size_t)(spent.ns / TEST_NS), nt, 8, &all);
    return all;
}

struct Star *star_near(const Select *s, const SourceList *sl, EvalCtx *ctx, const ResultCol *rcs, int ncols, const int *ref, const ExprList *wins, const JoinTopk *j, int64_t sorts_most) {
    enum { LITTLE = 60000 }; /* ns */
    const double ns = join_topk_ns(j);
    if (s->distinct || !star_likely(sl) || (!s->correlated && (ns < LITTLE || (s->where && expr_has_subquery(s->where))))) return NULL; /* (sets take longer to prepare) */
    Scan sc;
    EvalCtx own = *ctx; /* (the scan that is going on has its row there) */
    scan_init(&sc, sl, s->from, &own);
    sc.sorts = s->correlated; /* (the plan is kept for the join itself, too) */
    sc.sorts_most = sorts_most;
    access_plan_order(&sc, s->where);
    struct Star *star = star_of(&sc, j->src, ns > 1 ? ns : 1, s, rcs, ncols, ref, wins);
    return star && near_pays(star, s, ns) ? star : NULL;
}
