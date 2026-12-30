/* Grouping before joining: SELECT u.name, count(*) FROM comments c JOIN
 * users u ON u.id = c.user_id GROUP BY c.user_id joins every comment, but
 * all of one user find the same row of users. So the rows of the one
 * source that the aggregates read are grouped first, by the columns that
 * the rest of the query reads of it (its keys), and a table with one row
 * per group takes its place in the join. Each joined row then adds the
 * aggregates' states of its group instead of one row.
 *
 * Only where the order of rows does not show (own_order_free), and for
 * aggregates whose states can be added: count, min, max, and sums of
 * integers (or of anything, as long as nothing has to be added). */
#include "cold.h"
#include "functions.h"
#include "astwalk.h"
#include "rowmem.h"
#include "rows.h"
#include "select_int.h"

#include <string.h>

#ifndef OWN_ROWS
#define OWN_ROWS ROWS_FROM(4096)
#endif

enum { KEYS = 2 };

struct JoinGroups {
    Select *s;
    Source *src;            /* the source */
    Table *t;               /* … its table */
    Expr *where;            /* the query's own WHERE and FROM */
    FromItem *from;
    struct JoinPlan *plan;  /* … and how it is run */
    GroupScan g;
    Scan *parents;          /* not NULL: each row of the other table is a group (join_groups_parents), these are they */
    Expr *kept;             /* … that this lets through, */
    const Expr *key;        /* … with the source's rows whose key is the value of this there */
    bool all;               /* … also those without any (LEFT JOIN) */
};

/* The columns of source k that e reads outside of aggregates, added to
 * cols (of n so far; ncols: the rowid); -1: too many, or not known. */
static int key_columns(const SourceList *sl, int k, const Expr *e, int *cols, int n) {
    if (!e || n < 0 || e->konst || (e->kind == EX_FUNC && !e->win && aggregate_kind(e) != AGG_NONE)) return n;
    if (e->sub || e->win || e->kind == EX_MATCH || e->kind == EX_FTS_AUX) return access_reads(sl, e) >> k & 1 ? -1 : n;
    if (e->kind == EX_FUNC && e->fdef && e->fdef->nondet) return -1;
    const int c = access_level_col(sl, k, e);
    for (int i = 0; i < n && c >= 0; i++) {
        if (cols[i] == c) return n;
    }
    if (c >= 0) {
        if (n == KEYS) return -1;
        cols[n++] = c;
        return n;
    }
    n = key_columns(sl, k, e->a, cols, n);
    n = key_columns(sl, k, e->b, cols, n);
    n = key_columns(sl, k, e->c, cols, n);
    for (int i = 0; i < e->nargs; i++) n = key_columns(sl, k, e->args[i], cols, n);
    return n;
}

/* The source that all aggregates read (none does, count(*) alone: the
 * largest one; all: also of rows still in the file); -1: none, or aggregates of another kind.
 * *whole: the states of one cannot be added, DISTINCT's (each has to be one group's of the result). */
static int one_read(const SourceList *sl, bool all, Expr *const *calls, const AggKind *kinds, int nagg, bool *whole) {
    uint32_t reads = 0;
    for (int i = 0; i < nagg; i++) {
        if (kinds[i] == AGG_COUNT_STAR) continue;
        *whole = *whole || calls[i]->distinct;
        if (calls[i]->nargs != 1 || calls[i]->agg_filter ||
            (kinds[i] != AGG_COUNT && kinds[i] != AGG_SUM && kinds[i] != AGG_TOTAL && kinds[i] != AGG_AVG && kinds[i] != AGG_MIN && kinds[i] != AGG_MAX)) return -1;
        reads |= access_reads(sl, calls[i]->args[0]);
    }
    if (reads) return reads & (reads - 1) ? -1 : __builtin_ctz(reads);
    int k = 0;
    for (int i = 1; i < sl->n; i++) {
        if (all ? table_rows(sl->src[i].t) > table_rows(sl->src[k].t) : sl->src[i].t->rows.len > sl->src[k].t->rows.len) k = i;
    }
    return k;
}

/* Its rows are still in the file and may pass by once for this. */
static bool in_file(const Scan *sc, int k) { return sc->star_src == k + 1 && sc->sl->src[k].t->origin && !sc->sl->src[k].t->cold_work; }

static bool ordinary(const SourceList *sl, int k) {
    const Table *t = sl->src[k].t;
    return !t->fts && !t->stream && !t->gen && !(t->origin && t->rows.len < t->origin->root_rows) && !t->partial && !sl->src[k].lateral && !sl->src[k].flat && !sl->src[k].using_k;
}

/* Is column c of source k one of the GROUP BY terms, or equal to one? */
static bool in_group(const Scan *sc, const Select *s, int k, int c) {
    const SourceList *sl = sc->sl;
    for (int i = 0; i < s->ngroup; i++) {
        const Expr *g = s->group[i], *w;
        if (g->kind != EX_COLUMN || g->depth) continue;
        if (access_level_col(sl, k, g) == c) return true;
        int from;
        for (int j = 0; access_term(sc, j, &w, &from); j++) {
            if (w->kind != EX_BINARY || w->op != OP_EQ || w->coll) continue;
            if ((access_level_col(sl, k, w->a) == c && w->b->kind == EX_COLUMN && !w->b->depth && w->b->col == g->col) ||
                (access_level_col(sl, k, w->b) == c && w->a->kind == EX_COLUMN && !w->a->depth && w->a->col == g->col)) return true;
        }
    }
    return false;
}

/* About how many values column c of source k has that matter: those of its
 * rows, or as many as a table has that it is equal to a column of. */
static double values_of(Scan *sc, int k, int c) {
    const SourceList *sl = sc->sl;
    const Table *t = sl->src[k].t;
    double n = in_file(sc, k) ? (double)table_rows(t) : (double)t->rows.len / own_per_key(t, c, sc->ctx->arena);
    const Expr *w;
    int from;
    for (int j = 0; access_term(sc, j, &w, &from); j++) {
        if (w->kind != EX_BINARY || w->op != OP_EQ) continue;
        const Expr *x = access_level_col(sl, k, w->a) == c ? w->b : access_level_col(sl, k, w->b) == c ? w->a : NULL;
        const int s = x && x->kind == EX_COLUMN && !x->depth ? access_src_of_col(sl, x->col) : -1;
        const Table *o = s >= 0 && s != k ? sl->src[s].t : NULL;
        if (o && (double)(in_file(sc, k) ? table_rows(o) : o->rows.len) < n) n = (double)(in_file(sc, k) ? table_rows(o) : o->rows.len);
    }
    return n;
}

static bool sums(AggKind k) { return k == AGG_SUM || k == AGG_TOTAL || k == AGG_AVG; }

static Expr *both(Arena *a, Expr *x, Expr *y) {
    if (!x || !y) return x ? x : y;
    Expr *e = arena_alloc(a, sizeof *e);
    *e = (Expr){.kind = EX_BINARY, .op = OP_AND, .a = x, .b = y, .off = x->off};
    return e;
}

/* The groups' table: a row each, with the key columns and its number (from
 * 1) as the rowid. */
static Table *table_of(Db *db, const Table *t, const GroupScan *g, const int *cols, int n) {
    Table *to = table_shell((Table *)t);
    to->cold = false;
    to->uid = to->root = 0;
    to->auto_index = true;
    vec_push(&db->temps, to);
    Value *vals = xcalloc((size_t)t->ncols + 1, sizeof *vals);
    RowBulk bulk = {0};
    for (size_t i = 0; i < g->groups.len; i++) {
        for (int j = 0; j < n; j++) vals[cols[j]] = g->groups.items[i].key[j];
        rows_push(to, row_new_bulk(&bulk, to, vals, (int64_t)i + 1));
    }
    row_bulk_end(&bulk);
    free(vals);
    table_touch(to);
    return to;
}

typedef struct GroupPlan {
    int k;                       /* the source, */
    int cols[KEYS], n;           /* … its keys, */
    bool fixed;                  /* … a group of which is all of one group of the result (or no row of it) */
    const Expr *key;             /* not NULL: the other table's rows are the groups, by this column of theirs */
    double rows, groups;         /* … about so many of its rows count, and have so many different keys at most */
    Expr *own, *where, **on;     /* the conditions on it alone, the others */
} GroupPlan;

/* A column of t whose values are all there and different. */
static bool unique_column(const Table *t, int c) {
    if (c == t->ipk || (c == t->ncols && !t->norowid)) return true;
    for (size_t i = 0; i < t->keys.len; i++) {
        const TableKey *k = &t->keys.items[i];
        if (k->n == 1 && k->cols[0] == c && !key_coll(t, k, 0) && (t->norowid || t->cols[c].not_null)) return true;
    }
    return false;
}

/* Is each row of the first source a group, with nothing but its columns outside of the
 * aggregates? The GROUP BY term that says so, or NULL. */
static const Expr *of_first(const SourceList *sl, const Select *s) {
    const Table *p = sl->src[0].t;
    if (p->fts || p->stream || p->gen || p->partial) return NULL;
    const Expr *each = NULL;
    for (int i = 0; i < s->ngroup; i++) {
        const Expr *e = s->group[i];
        if (group_columns_upto(e, sl->width) > p->ncols) return NULL;
        if (!each && e->kind == EX_COLUMN && !e->depth && unique_column(p, access_level_col(sl, 0, e))) each = e;
    }
    if (!each) return NULL;
    int read = group_columns_upto(s->having, sl->width);
    for (int i = 0; i < s->nres && read <= p->ncols; i++) read = group_columns_upto(s->res[i], sl->width);
    for (int i = 0; i < s->norder && read <= p->ncols; i++) read = group_columns_upto(s->order[i].e, sl->width);
    return read <= p->ncols ? each : NULL;
}

/* FROM p LEFT JOIN c ON c.fk = p.key … GROUP BY p.id: p.key. (NULL: not so.)
 * where, on: what is not asked of c alone. */
static const Expr *parents_key(const SourceList *sl, const Select *s, int k, const Expr *where, const Expr *on) {
    const Table *c = sl->src[1].t;
    if (sl->n != 2 || k != 1 || !on || on->kind != EX_BINARY || on->op != OP_EQ || on->coll || on->rown) return NULL;
    if (where && (access_reads(sl, where) != 1 || expr_has_subquery(where))) return NULL;
    const Expr *key = access_reads(sl, on->a) == 1 ? on->a : on->b, *fk = key == on->a ? on->b : on->a;
    const int at = access_level_col(sl, 0, key), of = access_level_col(sl, 1, fk);
    if (at < 0 || of < 0 || of >= c->ncols) return NULL;
    const bool text = key->aff == AFF_TEXT, texts = fk->aff == AFF_TEXT;
    if (text != texts || (!text && ((key->aff != AFF_INTEGER && key->aff != AFF_REAL && key->aff != AFF_NUMERIC) || (fk->aff != AFF_INTEGER && fk->aff != AFF_REAL && fk->aff != AFF_NUMERIC)))) return NULL;
    return of_first(sl, s) ? key : NULL;
}

static bool plan_groups(Scan *sc, const Select *s, Expr *const *calls, const AggKind *kinds, int nagg, GroupPlan *p) {
    const SourceList *sl = sc->sl;
    const EvalCtx *ctx = sc->ctx;
    const Db *db = ctx->db;
    Arena *a = ctx->arena;
    if (!s->ngroup || s->correlated || sl->n < 2 || sl->n > 30 || sc->rj || sc->first || !sc->terms || sc->failed || sc->done || s->no_join_groups || db->plan || db->dry || !own_order_free(sc)) return false;
    bool whole = false;
    const int k = one_read(sl, sc->star_src > 0, calls, kinds, nagg, &whole);
    const bool file = k >= 0 && in_file(sc, k);
    if (k < 0 || !(file || ordinary(sl, k)) || table_rows(sl->src[k].t) < OWN_ROWS) return false;
    for (int i = 0; i < sl->n; i++) {
        if (sl->src[i].flat || sl->src[i].using_k || sl->src[i].lateral) return false;
    }
    double rows = (double)table_rows(sl->src[k].t), share = 1;
    for (int i = 0; i < sl->n && !file; i++) {
        const double p = own_share(sc, i);
        if (i == k) rows *= p;
        else share *= p;
    }
    if (rows < OWN_ROWS || share < 0.25) return false; /* (else the join reads few of them, by an index) */
    /* what is asked of the source alone goes into the scan of it; the rest reads its keys */
    Expr *own = NULL, *where = NULL, **on = arena_alloc(a, sizeof *on * (size_t)sl->n);
    int *cols = p->cols, n = 0, from;
    const Expr *w;
    for (int i = 0; access_term(sc, i, &w, &from); i++) {
        if (!w->konst && access_local_to(sl, k, w) && (sc->fills[k] ? from == k : !sc->fills[from])) {
            own = both(a, own, access_rebased(a, w, &sl->src[k]));
            continue;
        }
        Expr **rest = from ? &on[from] : &where;
        *rest = both(a, *rest, (Expr *)w);
        n = key_columns(sl, k, w, cols, n);
    }
    for (int i = 0; i < s->ngroup; i++) n = key_columns(sl, k, s->group[i], cols, n);
    for (int i = 0; i < s->nres; i++) n = key_columns(sl, k, s->res[i], cols, n);
    for (int i = 0; i < s->norder; i++) {
        if (!s->order_ref || s->order_ref[i] < 0) n = key_columns(sl, k, s->order[i].e, cols, n);
    }
    n = key_columns(sl, k, s->having, cols, n);
    if (n < 1) return false;
    const Table *t = sl->src[k].t;
    double groups = 1;
    bool fixed = true;
    for (int i = 0; i < n; i++) {
        if (cols[i] == t->ncols || cols[i] == t->ipk) return false; /* (groups of one row) */
        const int aff = t->cols[cols[i]].aff;
        if (aff != AFF_INTEGER && aff != AFF_REAL && aff != AFF_NUMERIC && aff != AFF_TEXT) return false; /* (1 and 1.0 would be one key) */
        groups *= values_of(sc, k, cols[i]);
        fixed = fixed && in_group(sc, s, k, cols[i]);
    }
    const Expr *key = n == 1 ? parents_key(sl, s, k, where, on[1]) : NULL;
    if (!key && (whole || groups * (file ? 2 : 4) > rows)) return false;
    for (int i = 0; i < nagg && !fixed && !key; i++) {
        if (sums(kinds[i]) && expr_affinity_of(calls[i]->args[0]) == AFF_REAL) return false; /* (agg_merge) */
    }
    *p = (GroupPlan){.k = k, .cols = {cols[0], n > 1 ? cols[1] : 0}, .n = n, .fixed = fixed || key, .key = key, .rows = rows, .groups = groups, .own = own, .where = where, .on = on};
    return true;
}

/* Does source j hang on others by its ON? The one it does on, or -1. *plain: by `its column = that one's` alone. */
static int hangs_on(const Scan *sc, int j, bool *plain) {
    const SourceList *sl = sc->sl;
    const Expr *w;
    int from, n = 0;
    uint32_t reads = 0;
    *plain = true;
    for (int i = 0; access_term(sc, i, &w, &from); i++) {
        if (from != j) continue;
        reads |= access_reads(sl, w);
        *plain = *plain && !n++ && w->kind == EX_BINARY && w->op == OP_EQ && !w->rown && w->a->kind == EX_COLUMN && w->b->kind == EX_COLUMN;
    }
    reads &= ~(1u << j);
    return reads && !(reads & (reads - 1)) ? __builtin_ctz(reads) : -1;
}

/* FROM p LEFT JOIN c ON c.pid = p.id LEFT JOIN d ON d.cid = c.id … GROUP BY p.id, where all aggregates
 * read d (*k), or tables looked up for its rows: d's rows by p.id as a star (starjoin.c), whose groups the
 * rows of p look up. The tables between d and p are joined to them as by inner joins: rows without one of
 * d would be NULLs that add nothing to the aggregates. *key: p.id, *kept: what WHERE asks of p. */
static struct Star *chain_of(Scan *sc, const Select *s, Expr *const *calls, const AggKind *kinds, int nagg, int *k, const Expr **key, Expr **kept) {
    const SourceList *sl = sc->sl;
    const Db *db = sc->ctx->db;
    Arena *a = sc->ctx->arena;
    if (sl->n < 3 || !nagg || !s->ngroup || s->correlated || s->outer_aggs || sc->rj || sc->first || !sc->terms || sc->failed || sc->done || s->no_join_groups || !db || db->plan || db->dry || !own_order_free(sc)) return NULL;
    for (int i = 0; i < sl->n; i++) {
        if ((i && !sc->fills[i]) || sl->src[i].t->fts) return NULL;
    }
    uint32_t reads = 0, beside = 0; /* (by the aggregates; those looked up) */
    for (int i = 0; i < nagg; i++) {
        if ((kinds[i] != AGG_COUNT && kinds[i] != AGG_SUM && kinds[i] != AGG_TOTAL && kinds[i] != AGG_AVG && kinds[i] != AGG_MIN && kinds[i] != AGG_MAX) || calls[i]->nargs != 1) return NULL;
        reads |= access_reads(sl, calls[i]->args[0]);
    }
    *k = 0;
    for (int i = 1; i < sl->n; i++) {
        if ((reads >> i & 1) && (!*k || table_rows(sl->src[i].t) > table_rows(sl->src[*k].t))) *k = i;
    }
    if (!*k || (reads & 1) || !(*key = of_first(sl, s))) return NULL;
    uint32_t path = 1;
    for (int j = *k; j; ) {
        bool plain;
        path |= 1u << j;
        j = hangs_on(sc, j, &plain);
        if (j < 0 || (j && path >> j & 1)) return NULL;
    }
    for (int j = 1; j < sl->n; j++) {
        bool plain;
        if (!(path >> j & 1) && hangs_on(sc, j, &plain) == *k && plain) beside |= 1u << j;
    }
    if (reads & ~(beside | 1u << *k)) return NULL;
    const bool file = in_file(sc, *k);
    if (!(file || ordinary(sl, *k)) || table_rows(sl->src[*k].t) < OWN_ROWS || (!file && own_share(sc, 0) < 0.25)) return NULL;
    const Expr *w;
    int from;
    *kept = NULL;
    for (int i = 0; access_term(sc, i, &w, &from); i++) {
        if (from) continue;
        if (access_reads(sl, w) != 1 || expr_has_subquery(w)) return NULL;
        *kept = both(a, *kept, (Expr *)w);
    }
    Select *d = arena_alloc(a, sizeof *d);
    d->from = arena_alloc(a, sizeof *d->from * (size_t)sl->n);
    memcpy(d->from, s->from, sizeof *d->from * (size_t)sl->n);
    for (int i = 1; i < sl->n; i++) d->from[i].join = path >> i & 1 ? JOIN_INNER : JOIN_LEFT;
    d->nfrom = sl->n;
    d->where = s->where;
    d->group = arena_alloc(a, sizeof *d->group);
    d->group[0] = (Expr *)*key;
    d->ngroup = 1;
    ResultCol *rcs = arena_alloc(a, sizeof *rcs * (size_t)nagg);
    for (int i = 0; i < nagg; i++) rcs[i].e = calls[i];
    Scan *x = arena_alloc(a, sizeof *x);
    EvalCtx *own = arena_alloc(a, sizeof *own); /* (its row is not the join's) */
    *own = *sc->ctx;
    scan_init(x, sl, d->from, own);
    x->star_src = sc->star_src;
    for (int i = 0; i < nagg; i++) { /* (a row of NULLs) */
        Value v;
        if (!eval_quiet(own, calls[i]->args[0], &v) || v.type != VT_NULL) return NULL;
    }
    access_terms(x, d->where);
    return x->failed ? NULL : star_of(x, *k, 1, d, rcs, nagg, NULL, &(ExprList){0});
}

bool join_groups_in_file(Scan *sc, const Select *s, Expr *const *calls, const AggKind *kinds, int nagg) {
    GroupPlan p;
    int k;
    const Expr *key;
    Expr *kept;
    return (chain_of(sc, s, calls, kinds, nagg, &k, &key, &kept) && in_file(sc, k)) || (plan_groups(sc, s, calls, kinds, nagg, &p) && in_file(sc, p.k));
}

/* The groups of the star st, by key, for the rows of the first source. */
static struct JoinGroups *chain_begin(Scan *sc, struct Star *st, const AggKind *kinds, int nagg, bool file, const Expr *key, Expr *kept) {
    Arena *a = sc->ctx->arena;
    st->ctx.err = arena_alloc(a, sizeof *st->ctx.err);
    Expr **calls = arena_alloc(a, sizeof *calls * (size_t)nagg);
    for (int i = 0; i < nagg; i++) calls[i] = st->rcs[i].e;
    Scan *x = arena_alloc(a, sizeof *x);
    scan_init(x, &st->sl, st->s->from, &st->ctx);
    x->can_stream = x->can_cover = x->any_order = file;
    scan_narrow(x, st->s->where);
    struct JoinGroups *j = arena_alloc(a, sizeof *j);
    j->g = (GroupScan){.sc = x, .s = st->s, .calls = calls, .kinds = kinds, .nagg = nagg, .bare_agg = -1, .copies = true};
    if (x->failed || !group_rows(&j->g)) {
        groups_free(&j->g);
        if (file) cold_unfill(x);
        return NULL;
    }
    j->parents = access_alone(sc, 0);
    j->kept = access_rebased(a, kept, &sc->sl->src[0]); /* (its rowid is no column of a row by itself) */
    j->key = key;
    j->all = true;
    return j;
}

struct JoinGroups *join_groups_begin(Scan *sc, Select *s, Expr *const *calls, const AggKind *kinds, int nagg, bool only_parents) {
    const SourceList *sl = sc->sl;
    EvalCtx *ctx = sc->ctx;
    Db *db = ctx->db;
    Arena *a = ctx->arena;
    GroupPlan p;
    int of;
    const Expr *key;
    Expr *kept;
    struct Star *chain = chain_of(sc, s, calls, kinds, nagg, &of, &key, &kept);
    if (chain) return chain_begin(sc, chain, kinds, nagg, in_file(sc, of), key, kept);
    if (!plan_groups(sc, s, calls, kinds, nagg, &p) || (only_parents && !p.key)) return NULL;
    const int k = p.k, n = p.n, *cols = p.cols;
    const Table *t = sl->src[k].t;
    const bool file = in_file(sc, k);
    Select *d = arena_alloc(a, sizeof *d);
    d->group = arena_alloc(a, sizeof *d->group * KEYS);
    d->ngroup = n;
    d->where = p.own;
    for (int i = 0; i < n; i++) {
        Expr *e = d->group[i] = arena_alloc(a, sizeof *e);
        *e = (Expr){.kind = EX_COLUMN, .name = t->cols[cols[i]].name, .col = cols[i], .aff = t->cols[cols[i]].aff};
    }
    Expr **mine = arena_alloc(a, sizeof *mine * (size_t)(nagg + 1));
    for (int i = 0; i < nagg; i++) mine[i] = access_rebased(a, calls[i], &sl->src[k]);
    if (file) { /* (cold_columns_used) */
        d->cols = arena_alloc(a, sizeof *d->cols * (size_t)(nagg + 1));
        for (int i = 0; i < nagg; i++) d->cols[d->ncols++].e = mine[i];
    }
    /* the source by itself */
    Source *src = arena_alloc(a, sizeof *src);
    *src = sl->src[k];
    src->base = 0;
    SourceList *one = arena_alloc(a, sizeof *one);
    *one = (SourceList){.src = src, .n = 1, .width = t->ncols + 1};
    DbError *scratch = arena_alloc(a, sizeof *scratch);
    EvalCtx *c = arena_alloc(a, sizeof *c);
    *c = *ctx;
    c->err = scratch;
    c->scope = one;
    c->sel = d;
    Scan *x = arena_alloc(a, sizeof *x);
    scan_init(x, one, &sc->items[k], c);
    x->can_stream = x->can_cover = x->any_order = file;
    scan_narrow(x, p.own);
    struct JoinGroups *j = arena_alloc(a, sizeof *j);
    j->g = (GroupScan){.sc = x, .s = d, .calls = mine, .kinds = kinds, .nagg = nagg, .bare_agg = -1, .copies = true, .runs = group_runs(x, d, false)};
    j->s = s;
    j->src = &sl->src[k];
    j->t = j->src->t;
    if (file) vec_reserve(&j->g.groups, (size_t)p.groups + 1);
    bool ok = !x->failed && group_rows(&j->g) && (p.key || (double)j->g.groups.len * 2 <= p.rows); /* (an error: whoever reads the row reports it) */
    for (size_t i = 0; i < j->g.groups.len && ok && !p.fixed; i++) {
        for (int m = 0; m < nagg; m++) ok = ok && !(sums(kinds[m]) && j->g.groups.items[i].states[m].approx);
    }
    if (!ok) {
        groups_free(&j->g);
        if (file) cold_unfill(x); /* (its rows have passed by; whoever joins them wants them again) */
        return NULL;
    }
    if (p.key) {
        j->parents = access_alone(sc, 0);
        j->kept = access_rebased(a, p.where, &sl->src[0]);
        j->key = p.key;
        j->all = sc->fills[1];
        return j;
    }
    j->where = s->where;
    j->from = s->from;
    j->plan = s->plan;
    s->plan = NULL;
    j->src->t = table_of(db, t, &j->g, cols, n);
    s->where = p.where;
    s->by_row = false;
    s->from = arena_alloc(a, sizeof *s->from * (size_t)sl->n);
    memcpy(s->from, j->from, sizeof *s->from * (size_t)sl->n);
    for (int i = 0; i < sl->n; i++) {
        s->from[i].on = p.on[i];
        const JoinKind was = s->from[i].join; /* (a condition that makes it another one may be gone from WHERE now) */
        if (was == JOIN_LEFT || was == JOIN_RIGHT || was == JOIN_FULL) s->from[i].join = sc->fills[i] ? JOIN_LEFT : JOIN_INNER;
    }
    return j;
}

bool join_groups_add(const struct JoinGroups *j, const EvalCtx *ctx, AggState *st, bool *lost) {
    const Value id = ctx->row[j->src->base + j->src->t->ncols];
    if (id.type != VT_INT) return false; /* (a LEFT JOIN found nothing: a row of NULLs) */
    const AggState *from = j->g.groups.items[id.u.i - 1].states;
    for (int i = 0; i < j->g.nagg && !*lost; i++) *lost = !agg_merge(&st[i], j->g.kinds[i], &from[i]);
    return true;
}

bool join_groups_parents(const struct JoinGroups *j) { return j->parents != NULL; }

/* The groups of the source by their key. */
typedef struct ByKey {
    int64_t first;
    uint64_t range;
    uint32_t *at;  /* integers close together: by key - first its group + 1, */
    KeyMap map;    /* … or all keys */
    size_t none;   /* the group of the NULLs, which no row has for a partner (SIZE_MAX: there is none) */
} ByKey;

static void by_key(ByKey *m, const GroupScan *g) {
    const size_t n = g->groups.len;
    int64_t lo = INT64_MAX, hi = INT64_MIN;
    bool ints = true;
    *m = (ByKey){.none = SIZE_MAX};
    keymap_init(&m->map);
    for (size_t i = 0; i < n; i++) {
        const Value *v = g->groups.items[i].key;
        if (v->type == VT_NULL) {
            m->none = i;
            continue;
        }
        ints = ints && v->type == VT_INT;
        if (ints) lo = v->u.i < lo ? v->u.i : lo, hi = v->u.i > hi ? v->u.i : hi;
    }
    if (ints && hi >= lo && (uint64_t)hi - (uint64_t)lo < n * 8 + 1024) {
        m->first = lo;
        m->range = (uint64_t)hi - (uint64_t)lo + 1;
        m->at = xcalloc(m->range, sizeof *m->at);
    }
    for (size_t i = 0; i < n; i++) {
        const Value *v = g->groups.items[i].key;
        bool fresh;
        if (!m->at) keymap_add(&m->map, v, 1, &fresh); /* (numbered as the groups are) */
        else if (i != m->none) m->at[(uint64_t)v->u.i - (uint64_t)m->first] = (uint32_t)i + 1;
    }
}

static size_t group_with(ByKey *m, const Value *v) {
    if (v->type == VT_NULL) return SIZE_MAX;
    if (!m->at) return keymap_find(&m->map, v, 1);
    if (v->type == VT_REAL && !(v->u.r >= -9223372036854775808.0 && v->u.r < 9223372036854775808.0 && (double)(int64_t)v->u.r == v->u.r)) return SIZE_MAX;
    const uint64_t x = (uint64_t)(v->type == VT_REAL ? (int64_t)v->u.r : v->u.i) - (uint64_t)m->first;
    return v->type > VT_REAL || x >= m->range || !m->at[x] ? SIZE_MAX : m->at[x] - 1;
}

bool join_groups_by_parent(const struct JoinGroups *j, GroupScan *g) {
    const Select *s = g->s;
    g->borrowed = true;
    Scan *x = j->parents;
    EvalCtx *ctx = x->ctx, *all = g->sc->ctx;
    Arena *a = ctx->arena;
    const Table *t = x->sl->src[0].t;
    const int ng = s->ngroup;
    bool ok = true;
    AggState *none = arena_alloc(a, sizeof *none * (size_t)(g->nagg + 1)); /* (a row of NULLs) */
    const Value *was = all->row;
    all->row = arena_alloc(a, sizeof(Value) * (size_t)(g->sc->sl->width + 1));
    for (int i = 0; i < g->nagg && ok; i++) ok = agg_step(&none[i], g->kinds[i], g->calls[i], all);
    all->row = was;
    ByKey m;
    by_key(&m, &j->g);
    ctx->sel = NULL;
    scan_narrow(x, j->kept);
    if (!j->kept) vec_reserve(&g->groups, t->rows.len);
    while (ok && scan_next(x, &ok)) {
        bool keep = true;
        if (!x->exact) ok = scan_where_ok(x, ctx, j->kept, &keep);
        if (!ok || !keep) continue;
        const Value id = v_int(ctx->rowid), *v = j->key->col < t->ncols ? &ctx->row[j->key->col] : &id;
        const size_t at = group_with(&m, v);
        if (at == SIZE_MAX && !j->all) continue;
        Group gr = {.row = ctx->row, .rowid = ctx->rowid, .states = at == SIZE_MAX ? none : j->g.groups.items[at].states};
        Value *key = gr.key = arena_alloc_raw(a, sizeof(Value) * (size_t)ng);
        for (int i = 0; i < ng && ok; i++) ok = eval_expr(ctx, s->group[i], &key[i]);
        vec_push(&g->groups, gr);
    }
    ok = ok && !x->failed;
    free(m.at);
    keymap_free(&m.map);
    return ok;
}

void join_groups_end(struct JoinGroups *j) {
    if (j->parents) {
        groups_free(&j->g);
        return;
    }
    j->src->t = j->t;
    j->s->where = j->where;
    j->s->by_row = false;
    j->s->from = j->from;
    j->s->plan = j->plan;
    groups_free(&j->g);
}
