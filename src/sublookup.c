/* Scalar subqueries on one table whose rows an index finds by values of the
 * query around them, without running them as a query (select_int.h). */
#include "colindex.h"
#include "colspans.h"
#include "functions.h"
#include "keyidx.h"
#include "narrow_int.h"
#include "select_int.h"
#include "util.h"
#include "vecscan.h"

#include <string.h>

enum { TERMS = 16, KEYS = 8, CALLS = 8, SIDES = 16, NEAR_FROM = 8 };

typedef struct SubLookup {
    bool ok;
    Table *t;
    const TableKey *k;       /* NULL: by the rowid */
    ColFinder finder;
    const Expr *key[KEYS];   /* the outer side for each of its first nkey columns */
    int aff[KEYS], nkey;
    Expr *rest[TERMS];       /* the other terms of WHERE */
    int nrest;
    const Expr *res;
    Expr *call[CALLS];       /* its aggregates (0: it is a value of the one row) */
    AggKind kind[CALLS];
    int ncall;
    const Expr *by[CALLS];   /* … or of the first one in this order, if there may be several */
    bool desc[CALLS];
    int nby;
    bool one_way;            /* there is but one index for it: the rows come in the order of SQLite's */
    struct SubLookup *side;  /* … nside of them find the rows, those of an OR (which is among rest) */
    int nside, any;          /* (any: which of rest) */
    bool near;               /* rest has a condition on a distance between vectors */
    uint32_t *rows;          /* … these, room for so many */
    size_t room;
} SubLookup;

enum { INNER = 1, OUTER = 2, OTHER = 4 };

/* Whose columns e reads; OTHER: something in it is not for here. */
static int reads(const Expr *e) {
    if (!e) return 0;
    if (e->kind == EX_COLUMN) return e->depth ? OUTER : INNER;
    if (e->sub || e->win || e->kind == EX_SUBQUERY || e->kind == EX_EXISTS || e->kind == EX_STAR || e->kind == EX_ROW || e->kind == EX_MATCH) return OTHER;
    if (e->kind == EX_FUNC && (!e->fdef || aggregate_kind(e) != AGG_NONE)) return OTHER;
    int r = reads(e->a) | reads(e->b) | reads(e->c);
    for (int i = 0; i < e->nargs; i++) r |= reads(e->args[i]);
    return r;
}

/* The aggregates in e, whose values the order of the rows does not change;
 * no column but in them. */
static bool calls_in(SubLookup *l, Expr *e) {
    if (!e) return true;
    if (e->kind == EX_COLUMN) return e->depth > 0;
    if (e->kind == EX_FUNC && !e->win && aggregate_kind(e) != AGG_NONE) {
        const AggKind k = aggregate_kind(e);
        if (l->ncall == CALLS || !e->agg || e->agg_out || e->distinct || e->nagg_order || k == AGG_GROUP_CONCAT || k == AGG_JSON_ARRAY || k == AGG_JSON_OBJECT || k == AGG_PERCENTILE) return false;
        for (int i = 0; i < e->nargs; i++) {
            if (k != AGG_COUNT_STAR && reads(e->args[i]) & OTHER) return false;
        }
        l->kind[l->ncall] = k;
        l->call[l->ncall++] = e;
        return true;
    }
    if (e->sub || e->win || e->kind == EX_SUBQUERY || e->kind == EX_EXISTS || e->kind == EX_STAR || e->kind == EX_ROW || e->kind == EX_MATCH) return false;
    if (!calls_in(l, e->a) || !calls_in(l, e->b) || !calls_in(l, e->c)) return false;
    for (int i = 0; i < e->nargs; i++) {
        if (!calls_in(l, e->args[i])) return false;
    }
    return true;
}

typedef struct Equal {
    int col; /* -1: the rowid */
    const Expr *own, *out;
    Expr *term;
} Equal;

/* w is `own column = outer value`, compared byte by byte and without
 * converting the column. */
static bool equal(const Table *t, Expr *w, Equal *q) {
    if (w->kind != EX_BINARY || w->op != OP_EQ || w->coll) return false;
    for (int side = 0; side < 2; side++) {
        const Expr *own = side ? w->b : w->a, *out = side ? w->a : w->b;
        if (own->kind != EX_COLUMN || own->depth || reads(out) != OUTER) continue;
        const int col = own->col < 0 || own->col == t->ipk || own->col == t->ncols ? -1 : own->col;
        if (narrow_converts(out, col < 0 ? AFF_INTEGER : own->aff)) return false;
        *q = (Equal){col, own, out, w};
        return true;
    }
    return false;
}

/* The key (or index) most of whose first columns the equalities q give.
 * Which one SQLite takes shows in the sums of reals, and in 1 or 1.0 as the
 * least value: such are left to a run of the query if there are several. */
static void choose(SubLookup *l, const Equal *q, int nq, bool *unique) {
    const Table *t = l->t;
    int best[KEYS], nbest = 0;
    *unique = false;
    for (int i = 0; i < nq; i++) {
        if (q[i].col >= 0) continue;
        *unique = l->one_way = true;
        l->key[0] = q[i].out;
        l->aff[0] = AFF_INTEGER;
        l->nkey = 1;
        for (int j = 0; j < nq; j++) {
            if (j != i) l->rest[l->nrest++] = q[j].term;
        }
        return;
    }
    const size_t nk = t->keys.len;
    int ways = 0;
    for (size_t i = 0; i < nk + t->indexes.len; i++) {
        const TableKey *k = i < nk ? &t->keys.items[i] : &t->indexes.items[i - nk];
        int at[KEYS], n = 0;
        for (; n < k->n && n < KEYS; n++) {
            int j = 0;
            while (j < nq && (q[j].col != k->cols[n] || key_coll(t, k, n))) j++;
            if (j == nq) break;
            at[n] = j;
        }
        const bool one = i < nk && n == k->n;
        ways += n > 0;
        if (!n || *unique > one || (*unique == one && n <= nbest)) continue;
        l->k = k;
        nbest = n;
        *unique = one;
        memcpy(best, at, sizeof(int) * (size_t)n);
    }
    l->one_way = ways == 1 && !t->xindexes.len;
    for (int j = 0; j < nq; j++) {
        bool used = false;
        for (int n = 0; n < nbest; n++) used = used || best[n] == j;
        if (!used) l->rest[l->nrest++] = q[j].term;
    }
    for (int n = 0; n < nbest; n++) {
        l->key[n] = q[best[n]].out;
        l->aff[n] = q[best[n]].own->aff;
    }
    l->nkey = nbest;
}

static bool terms(SubLookup *l, Expr *w, Equal *q, int *nq) {
    if (w->kind == EX_BINARY && w->op == OP_AND) return terms(l, w->a, q, nq) && terms(l, w->b, q, nq);
    if (*nq + l->nrest == TERMS || (reads(w) & OTHER)) return false;
    if (equal(l->t, w, &q[*nq])) ++*nq;
    else l->rest[l->nrest++] = w;
    return true;
}

/* The first row by columns as they are (NULLs first, DESC: last). */
static bool order_by(SubLookup *l, const Select *sub, const ReadySelect *r) {
    if (sub->norder > CALLS) return false;
    for (int i = 0; i < sub->norder; i++) {
        const OrderTerm *o = &sub->order[i];
        const Expr *e = r->ref && r->ref[i] >= 0 ? l->res : o->e;
        if (e->kind != EX_COLUMN || e->depth || o->nulls || expr_collation(e)) return false;
        l->by[i] = e;
        l->desc[i] = o->desc;
    }
    l->nby = sub->norder;
    return l->nby > 0;
}

/* No equality finds the rows, but one of the terms is an OR (or a list)
 * whose sides all have one. */
static bool by_sides(const EvalCtx *ctx, SubLookup *l) {
    for (int i = 0; i < l->nrest && !l->nside; i++) {
        const Expr *w = l->rest[i], *at[SIDES];
        if (w->kind != EX_IN && !(w->kind == EX_BINARY && w->op == OP_OR)) continue;
        const int n = or_sides_of(eval_kept(ctx), w, at, 0, SIDES);
        l->any = i;
        if (n < 2 || n > SIDES) continue;
        l->side = arena_alloc(eval_kept(ctx), sizeof *l->side * (size_t)n);
        for (l->nside = 0; l->nside < n; l->nside++) {
            SubLookup *s = &l->side[l->nside];
            Equal q[TERMS];
            int nq = 0;
            bool unique;
            s->t = l->t;
            if (!terms(s, (Expr *)at[l->nside], q, &nq) || !nq) break;
            choose(s, q, nq, &unique);
            if (!s->nkey) break;
        }
        if (l->nside < n) l->nside = 0;
    }
    return l->nside > 0;
}

/* Is it a plain query on one table, *l's? */
static bool one_table(const EvalCtx *ctx, const Expr *e, SubLookup *l) {
    const Select *sub = e->sub;
    const ReadySelect *r = sub->ready;
    if (sub->compound || sub->next || sub->values || r->sl->n != 1 || (r->ncols != 1 && e->kind != EX_EXISTS) || sub->ngroup || sub->having || sub->nwin || sub->offset || sub->nctes || sub->outer_aggs || !sub->where || r->embeds || r->made || sub->from[0].indexed_by) return false;
    if (sub->limit && !(sub->limit->kind == EX_LITERAL && sub->limit->lit.type == VT_INT && sub->limit->lit.u.i > 0)) return false;
    l->t = r->sl->src[0].t;
    l->res = r->rcs[0].e;
    return l->t != ((const Db *)ctx->db)->changing;
}

static bool has_distance(const Expr *e) {
    if (!e) return false;
    if (e->kind == EX_FUNC && e->fdef && strncmp(e->fdef->name, "vec_distance", 12) == 0) return true;
    if (has_distance(e->a) || has_distance(e->b) || has_distance(e->c)) return true;
    for (int i = 0; i < e->nargs; i++) {
        if (has_distance(e->args[i])) return true;
    }
    return false;
}

/* SELECT DISTINCT b … ORDER BY k: of several rows with one b the first that is
 * come by gives the k, which need not be the smallest. */
static bool first_of_equals(const Select *sub, const ReadySelect *r) {
    return sub->distinct && sub->norder && !(r->ref && r->ref[0] == 0 && looks_alike(r->rcs[0].e));
}

static SubLookup *plan(const EvalCtx *ctx, const Expr *e) {
    const Select *sub = e->sub;
    SubLookup *l = arena_alloc(eval_kept(ctx), sizeof *l);
    const ReadySelect *r = sub->ready;
    if (!one_table(ctx, e, l)) return l;
    Equal q[TERMS];
    int nq = 0;
    bool unique;
    if (!terms(l, sub->where, q, &nq)) return l;
    choose(l, q, nq, &unique);
    if (!l->nkey && !by_sides(ctx, l)) return l;
    if (e->kind == EX_EXISTS) {
        if (r->grouped) return l;
        l->res = NULL;
    } else if (r->grouped) {
        if (sub->limit || sub->norder || sub->distinct || !calls_in(l, (Expr *)l->res) || !l->ncall) return l;
        for (int c = 0; c < l->ncall && !l->one_way; c++) {
            if ((l->kind[c] == AGG_MIN || l->kind[c] == AGG_MAX) && !looks_alike(l->call[c]->args[0])) return l;
        }
    } else if ((!unique && (first_of_equals(sub, r) || !order_by(l, sub, r))) || (reads(l->res) & OTHER)) {
        return l;
    }
    for (int i = 0; i < l->nrest && !l->near; i++) l->near = has_distance(l->rest[i]);
    l->ok = true;
    return l;
}

/* … by a column that is no key. */
static bool one_found(const EvalCtx *ctx, const Expr *e, size_t most, SubOneRow *q) {
    SubLookup *l = arena_alloc(ctx->arena, sizeof *l);
    Equal by[TERMS];
    int n = 0;
    if (!one_table(ctx, e, l) || l->t->rows.len > most || e->sub->ready->grouped || !terms(l, e->sub->where, by, &n) || l->nrest + n > TERMS) return false;
    if (e->kind == EX_EXISTS) l->res = NULL;
    else if (reads(l->res) & OTHER) return false;
    for (int i = 0; i < n; i++) {
        if (by[i].col < 0 || l->t->cols[by[i].col].coll || !key_found(l->t, by[i].col)) continue;
        for (int j = 0; j < n; j++) {
            if (j != i) l->rest[l->nrest++] = by[j].term;
        }
        *q = (SubOneRow){.src = &e->sub->ready->sl->src[0], .t = l->t, .by = by[i].col, .key = by[i].out, .res = l->res, .rest = l->rest, .nrest = l->nrest};
        return true;
    }
    return false;
}

bool sub_one_row(const EvalCtx *ctx, const Expr *e, size_t most, SubOneRow *q) {
    Select *sub = e->sub;
    if (!sub->ready || sub->ready->of != sub) return false;
    if (!sub->lookup) sub->lookup = plan(ctx, e);
    const SubLookup *l = sub->lookup;
    const bool key = l->ok && !l->ncall && !l->nside && !l->nby && l->nkey == 1 &&
                     (!l->k || (l->k->n == 1 && l->k >= l->t->keys.items && l->k < l->t->keys.items + l->t->keys.len)); /* (not an index) */
    if (!key) return one_found(ctx, e, most, q);
    *q = (SubOneRow){.src = &sub->ready->sl->src[0], .t = l->t, .by = l->k ? l->k->cols[0] : -1, .key = l->key[0], .res = l->res, .rest = l->rest, .nrest = l->nrest};
    return true;
}

static uint32_t *room_for(EvalCtx *ctx, SubLookup *l, size_t n) {
    if (n > l->room) {
        uint32_t *rows = arena_alloc_raw(eval_kept(ctx), sizeof *rows * 2 * n);
        if (l->room) memcpy(rows, l->rows, sizeof *rows * l->room);
        l->rows = rows;
        l->room = 2 * n;
    }
    return l->rows;
}

static bool find(EvalCtx *in, SubLookup *l, const uint32_t **pos, size_t *from, size_t *n);

/* … those of all sides, each once. */
static bool find_sides(EvalCtx *in, SubLookup *l, const uint32_t **pos, size_t *from, size_t *n) {
    size_t all = 0;
    *from = 0;
    for (int i = 0; i < l->nside; i++) {
        const uint32_t *at;
        size_t first, m;
        if (!find(in, &l->side[i], &at, &first, &m)) return false;
        room_for(in, l, all + m);
        for (size_t j = 0; j < m; j++) l->rows[all++] = at ? at[j] : (uint32_t)(first + j);
    }
    u32_sort(l->rows, all);
    *n = 0;
    for (size_t i = 0; i < all; i++) {
        if (!i || l->rows[i] != l->rows[*n - 1]) l->rows[(*n)++] = l->rows[i];
    }
    *pos = l->rows;
    return true;
}

/* The rows for the current row outside, by position: *pos, or from *from on. */
static bool find(EvalCtx *in, SubLookup *l, const uint32_t **pos, size_t *from, size_t *n) {
    if (l->nside) return find_sides(in, l, pos, from, n);
    Value v[KEYS];
    *pos = NULL;
    *from = *n = 0;
    for (int i = 0; i < l->nkey; i++) {
        if (!narrow_converted(in, l->key[i], l->aff[i], &v[i])) return false;
        if (v[i].type == VT_NULL) return true; /* (equal to nothing) */
    }
    if (l->k) return colfinder_find(&l->finder, l->t, l->k, &(KeyProbe){.eq = v, .neq = l->nkey}, eval_kept(in), in->arena, pos, n);
    size_t to;
    if (!colidx_rowid_span(l->t, v, false, v, false, from, &to)) return false;
    *n = to - *from;
    return true;
}

/* Is row r before best in the order asked for? 0: as good. */
static int before(const SubLookup *l, const Row *r, const Row *best) {
    for (int i = 0; i < l->nby; i++) {
        const int col = l->by[i]->col;
        const bool rowid = col < 0 || col == l->t->ncols;
        const int c = rowid ? (r->rowid > best->rowid) - (r->rowid < best->rowid) : value_compare(r->vals[col], best->vals[col]);
        if (c) return l->desc[i] ? c : -c;
    }
    return 0;
}

/* Does the row in in->row pass l's terms (but number `but`)? -1: an error. */
static int passes(EvalCtx *in, const SubLookup *l, int but) {
    bool yes;
    for (int j = 0; j < l->nrest; j++) {
        if (j == but) continue;
        if (!eval_test(in, l->rest[j], false, &yes)) return -1;
        if (!yes) return 0;
    }
    return 1;
}

/* EXISTS: 1 if a side finds a row, 0 if not, -1 an error, 2 it cannot be told so. */
static int side_exists(EvalCtx *in, SubLookup *l, size_t *looked) {
    for (int i = 0; i < l->nside; i++) {
        const uint32_t *pos;
        size_t from, n;
        if (!find(in, &l->side[i], &pos, &from, &n)) return 2;
        for (size_t j = 0; j < n; j++) {
            const Row *r = l->t->rows.items[pos ? pos[j] : from + j];
            in->row = r->vals;
            in->rowid = r->rowid;
            int ok = passes(in, &l->side[i], -1);
            if (ok == 1) ok = passes(in, l, l->any);
            ++*looked;
            if (ok) return ok;
        }
    }
    return 0;
}

int sub_lookup(EvalCtx *ctx, const Expr *e, const Value **vals, size_t *n) {
    static const Value one = {.type = VT_INT, .u.i = 1};
    Select *sub = e->sub;
    if (!sub->ready || sub->ready->of != sub) return 0;
    SubLookup *l = sub->lookup;
    if (!l) l = sub->lookup = plan(ctx, e);
    if (!l->ok) return 0;
    EvalCtx in = {.arena = ctx->arena, .keep = ctx->keep, .err = ctx->err, .subquery = ctx->subquery, .db = ctx->db, .parent = ctx, .sel = sub, .scope = sub->ready->sl};
    const uint32_t *pos;
    size_t from, found = 0;
    if (l->nside && !l->res) {
        const int is = side_exists(&in, l, &found);
        sub->xspent += 200 + 40 * (int64_t)found;
        *n = is == 1;
        *vals = &one;
        return is == 2 ? 0 : is < 0 ? -1 : 1;
    }
    if (!find(&in, l, &pos, &from, &found)) return 0;
    if (l->near && found >= NEAR_FROM) { /* (their distances together, and none that is too large) */
        uint32_t *rows = room_for(ctx, l, found);
        for (size_t j = 0; j < found && pos != rows; j++) rows[j] = pos ? pos[j] : (uint32_t)(from + j);
        pos = rows;
        l->near = near_some(&in, &sub->ready->sl->src[0], l->rest, l->nrest, rows, &found);
    }
    AggState st[CALLS];
    if (l->ncall) memset(st, 0, sizeof *st * (size_t)l->ncall);
    const Row *best = NULL;
    *n = l->ncall > 0;
    bool rows = !l->ncall || l->nrest; /* (else they need not be read if they are only counted) */
    for (int c = 0; c < l->ncall && !rows; c++) rows = l->kind[c] != AGG_COUNT_STAR;
    for (int c = 0; c < l->ncall && !rows; c++) st[c].count = (int64_t)found;
    for (size_t i = 0; i < found && rows; i++) {
        const Row *r = l->t->rows.items[pos ? pos[i] : from + i];
        in.row = r->vals;
        in.rowid = r->rowid;
        const int ok = passes(&in, l, -1);
        if (ok < 0) return -1;
        if (!ok) continue;
        if (!l->ncall) {
            const int first = best ? before(l, r, best) : 1;
            if (!first) return 0; /* (which of the two is a matter of the way they are found) */
            if (first > 0) best = r;
            *n = 1;
            if (l->nby) continue;
            break;
        }
        for (int c = 0; c < l->ncall; c++) {
            if (!agg_step(&st[c], l->kind[c], l->call[c], &in)) return -1;
        }
    }
    sub->xspent += 150 + 40 * (int64_t)found; /* (about as many ns) */
    if (!*n) return 1;
    if (!l->res) *vals = &one;
    if (!l->res) return 1;
    if (best) in.row = best->vals, in.rowid = best->rowid;
    if (!l->ncall && l->res->kind == EX_COLUMN && !l->res->depth && l->res->col >= 0 && l->res->col < l->t->ncols) {
        *vals = &in.row[l->res->col];
        return 1;
    }
    Value fin[CALLS], *v = arena_alloc_raw(ctx->arena, sizeof *v);
    for (int c = 0; c < l->ncall; c++) {
        if (st[c].approx && !l->one_way) l->ok = false;
        if (!l->ok) return 0;
        if (!agg_final(&st[c], l->kind[c], l->call[c], &in, &fin[l->call[c]->agg - 1])) return -1;
    }
    if (l->ncall) {
        in.agg_vals = fin;
        in.row = NULL;
    }
    if (!eval_expr(&in, l->res, v)) return -1;
    *vals = v;
    if (l->ncall && !found) sub_groups_none(sub, v, 1);
    return 1;
}
