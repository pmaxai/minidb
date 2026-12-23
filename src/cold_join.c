#include "cold_int.h"

#include "colindex.h"
#include "fts_cold.h"
#include "store.h"

#include <stdlib.h>
#include <string.h>

/* ---- joins ----
 *
 * A term `k.id = expression of one other source j` (ON or WHERE), once j
 * has few rows in memory, names the only rows of k that can join: the
 * expression's values. A LEFT JOIN's ON says nothing about the tables
 * before it, unless WHERE wants a row of the joined table. */

/* The one source e reads, -1 for none (a constant), -2 for others or a
 * node that is not computed from its row alone. */
static int one_source(const SourceList *sl, const Expr *e) {
    if (!e || e->konst) return -1;
    if (e->kind == EX_COLUMN) return e->depth == 0 ? access_src_of_col(sl, e->col) : -1;
    if (e->sub || e->kind == EX_SUBQUERY || e->kind == EX_EXISTS || e->win || e->kind == EX_MATCH ||
        e->kind == EX_FTS_AUX || e->kind == EX_STAR || (e->kind == EX_FUNC && !e->fdef)) {
        return -2;
    }
    int one = -1;
    for (int i = -3; i < e->nargs; i++) {
        int s = one_source(sl, i == -3 ? e->a : i == -2 ? e->b : i == -1 ? e->c : e->args[i]);
        if (s == -2 || (s >= 0 && one >= 0 && s != one)) return -2;
        if (s >= 0) one = s;
    }
    return one;
}

typedef struct JoinFill {
    Scan *sc;
    int k;             /* the source to fill */
    const Table *t;    /* its table in the file */
    const bool *open;  /* per source: a stand-in still empty */
} JoinFill;

/* A term own = key: own an expression of k's columns (a column: col, the
 * rowid: the table's number of columns, else -1), key one of source j
 * (-1: a constant). */
typedef struct JoinKey {
    const Expr *own, *key;
    int col, coll, j;
} JoinKey;

static int join_keys(const JoinFill *f, const Expr *w, JoinKey *out) {
    const SourceList *sl = f->sc->sl;
    const Expr *t[AND_TERMS];
    const int nt = narrow_terms(w, t, 0);
    int n = 0;
    for (int i = 0; i < nt; i++) {
        if (t[i]->kind != EX_BINARY || t[i]->op != OP_EQ) continue;
        for (int side = 0; side < 2; side++) {
            const Expr *own = side ? t[i]->b : t[i]->a, *key = side ? t[i]->a : t[i]->b;
            while (own->kind == EX_COLLATE) own = own->a;
            if (one_source(sl, own) != f->k) continue;
            const int j = one_source(sl, key);
            if (j == -2 || j == f->k || (j >= 0 && (f->open[j] || sl->src[j].lateral))) continue;
            if (narrow_converts(key, expr_affinity_of(own))) continue; /* (the column's side) */
            out[n++] = (JoinKey){own, key, access_level_col(sl, f->k, own), t[i]->coll, j};
            break;
        }
    }
    return n;
}

/* The value of x's key now, as the comparison converts it. */
static bool key_now(EvalCtx *ctx, const JoinKey *x, bool rowid, Value *v) {
    if (!narrow_converted(ctx, x->key, rowid ? AFF_INTEGER : expr_affinity_of(x->own), v)) return false; /* (the join reports it) */
    *v = value_coll_key(ctx->arena, *v, x->coll);
    return true;
}

/* How many rows x's key comes from; false: too many to look up a value of
 * each. */
static bool key_rows(const JoinFill *f, int j, size_t *n) {
    *n = j >= 0 ? f->sc->sl->src[j].t->rows.len : 1;
    return *n * cold_descent(f->sc->ctx->db, f->t) <= f->t->root_rows;
}

static bool by_rowid(const JoinFill *f, const JoinKey *x, Need *need) {
    Scan *sc = f->sc;
    size_t n, m = 0;
    if (!key_rows(f, x->j, &n)) return false;
    int64_t *ids = arena_alloc_raw(sc->ctx->arena, sizeof *ids * (n + 1));
    for (size_t i = 0; i < n; i++) {
        if (x->j >= 0) scan_fill(sc, x->j, sc->sl->src[x->j].t->rows.items[i]);
        Value v;
        if (!key_now(sc->ctx, x, true, &v)) return false;
        if (v.type == VT_INT) ids[m++] = v.u.i;
    }
    need->ids = ids;
    need->nids = cold_unique_ids(ids, m);
    return true;
}

static int cmp_pair(const void *a, const void *b) {
    const KeyPair *x = a, *y = b;
    return x->lo0 != y->lo0 ? (x->lo0 > y->lo0) - (x->lo0 < y->lo0) : (x->lo1 > y->lo1) - (x->lo1 < y->lo1);
}

/* The rows of k whose items 0 and 1 (NULL: any) in index ix have the values
 * of their keys for some row of the keys' source. */
static bool by_index(const JoinFill *f, const Index *ix, const JoinKey *x, const JoinKey *y, Need *need) {
    Scan *sc = f->sc;
    EvalCtx *ctx = sc->ctx;
    const int j = x->j >= 0 ? x->j : y ? y->j : -1;
    size_t n, m = 0;
    ColdIndex c;
    if (!key_rows(f, j, &n) || !cold_index_open(ctx->db, f->t, ix, &c)) return false;
    KeyPair *p = arena_alloc_raw(ctx->arena, sizeof *p * (n + 1));
    for (size_t i = 0; i < n; i++) {
        if (j >= 0) scan_fill(sc, j, sc->sl->src[j].t->rows.items[i]);
        Value v, u = v_null();
        if (!key_now(ctx, x, false, &v) || (y && !key_now(ctx, y, false, &u))) return false;
        if (v.type == VT_NULL || (y && u.type == VT_NULL)) continue;
        const uint64_t a = colidx_prefix(v), b = y ? colidx_prefix(u) : 0;
        p[m++] = (KeyPair){a, a, b, y ? b : UINT64_MAX};
    }
    if (m > 1) qsort(p, m, sizeof *p, cmp_pair);
    size_t o = 0;
    for (size_t i = 0; i < m; i++) {
        if (!o || cmp_pair(&p[i], &p[o - 1]) != 0) p[o++] = p[i];
    }
    uint64_t total;
    return cold_index_count(&c, ctx->arena, p, (int)o, cold_index_most(ctx->db, f->t), &total) && cold_index_ids(&c, ctx->arena, need);
}

/* The key for item i of ix that comes from source j or a constant (j -2:
 * from any). */
static const JoinKey *key_for(const JoinFill *f, const JoinKey *x, int n, const Index *ix, int i, int j) {
    const Source *s = &f->sc->sl->src[f->k];
    for (int k = 0; i < ix->n && k < n; k++) {
        if (j != -2 && x[k].j >= 0 && x[k].j != j && j >= 0) continue;
        if (ix->k ? !x[k].coll && !key_coll(s->t, ix->k, i) && x[k].col >= 0 && x[k].col == ix->k->cols[i]
                  : x[k].coll == ix->xp->coll[i] && xpath_same(x[k].own, ix->xp->e[i], s->base)) {
            return &x[k];
        }
    }
    return NULL;
}

/* The rows of k that the terms of the AND chain w allow: `k.id = key`, or
 * through an index, by its first two items if it can be. */
static bool join_term(const JoinFill *f, const Expr *w, Need *need) {
    if (!w) return false;
    JoinKey x[AND_TERMS];
    const int n = join_keys(f, w, x);
    for (int i = 0; i < n; i++) {
        if ((x[i].col == f->t->ncols || (x[i].col >= 0 && x[i].col == f->t->ipk)) && by_rowid(f, &x[i], need)) return true;
    }
    if (!n) return false;
    Table *to = f->sc->sl->src[f->k].t;
    int nxp;
    const XPath *xp = xpaths_of(f->sc->ctx->db, to, &nxp);
    for (int two = 1; two >= 0; two--) {
        Index ix;
        for (size_t i = 0; ix_at(to, xp, nxp, i, &ix); i++) {
            if (ix.automatic || (ix.xp && ix.xp->where)) continue; /* (partial: its condition may not hold) */
            const JoinKey *a = key_for(f, x, n, &ix, 0, -2), *b = a ? key_for(f, x, n, &ix, 1, a->j) : NULL;
            if (a && (b != NULL) == two && by_index(f, &ix, a, b, need)) return true;
        }
    }
    return false;
}

/* Can w be true only for rows in which source x takes part (a LEFT JOIN's
 * ON matched)? */
static bool wants_source(const SourceList *sl, const Expr *w, int x) {
    if (w->kind != EX_BINARY) return false;
    switch (w->op) {
    case OP_AND: return wants_source(sl, w->a, x) || wants_source(sl, w->b, x);
    case OP_ISNOT:
        return w->b->kind == EX_LITERAL && w->b->lit.type == VT_NULL && access_level_col(sl, x, w->a) >= 0;
    case OP_EQ: case OP_NE: case OP_LT: case OP_LE: case OP_GT: case OP_GE:
        return access_level_col(sl, x, w->a) >= 0 || access_level_col(sl, x, w->b) >= 0;
    default: return false;
    }
}

/* The rows of k that w, a term of WHERE, can be true for: `k.id = …`; or by
 * the ON of a source that w wants; or, if w is an OR, those of each side
 * (kw.id IS NOT NULL OR mv.id IS NOT NULL: the hybrid search of SPEC). */
static bool where_term(const JoinFill *f, const Expr *w, Need *need) {
    if (!w || w->kind != EX_BINARY) return false;
    if (w->op == OP_OR) {
        Need a = {0}, b = {0};
        if (!where_term(f, w->a, &a) || !where_term(f, w->b, &b)) return false;
        int64_t *ids = arena_alloc_raw(f->sc->ctx->arena, sizeof *ids * ((size_t)a.nids + (size_t)b.nids + 1));
        if (a.nids) memcpy(ids, a.ids, sizeof *ids * (size_t)a.nids);
        if (b.nids) memcpy(ids + a.nids, b.ids, sizeof *ids * (size_t)b.nids);
        need->ids = ids;
        need->nids = cold_unique_ids(ids, (size_t)a.nids + (size_t)b.nids);
        return true;
    }
    if (join_term(f, w, need)) return true;
    if (w->op == OP_AND && (where_term(f, w->a, need) || where_term(f, w->b, need))) return true;
    for (int x = 1; x < f->sc->sl->n; x++) {
        if (x != f->k && wants_source(f->sc->sl, w, x) && join_term(f, f->sc->items[x].on, need)) return true;
    }
    return false;
}

static bool join_need(const JoinFill *f, const Expr *where, Need *need) {
    memset(need, 0, sizeof *need);
    if (where_term(f, where, need)) return true;
    for (int j = f->k ? f->k : 1; j < f->sc->sl->n; j++) {
        const FromItem *it = &f->sc->items[j];
        if ((j == f->k || it->join != JOIN_LEFT) && join_term(f, it->on, need)) return true;
    }
    return false;
}

/* Stand-ins are filled as soon as a term names their rows; when none can
 * be, the first one left is read whole. */
bool cold_fill_join(Scan *sc, const Expr *where) {
    Db *db = sc->ctx->db;
    int n = sc->sl->n, left = 0;
    bool *open = arena_alloc(sc->ctx->arena, sizeof(bool) * (size_t)n);
    for (int k = 0; k < n; k++) {
        const Table *to = sc->sl->src[k].t;
        left += open[k] = to->origin && !to->cold_work;
    }
    for (int k = 0; sc->rj && k < n; k++) { /* RIGHT / FULL JOIN: every row of every item */
        if (open[k] && !cold_give_way(sc, k)) return false;
        if (open[k]) open[k] = false, left--;
    }
    while (left) {
        int got = -1, first = -1;
        for (int k = 0; k < n && got < 0; k++) {
            if (!open[k]) continue;
            if (first < 0) first = k;
            Table *to = sc->sl->src[k].t, *t = to->origin;
            if (to->matched) {
                bool ok = true;
                if (!fts_cold_fill(sc, k, t, to, where, &ok) && !(ok && cold_give_way(sc, k))) return ok ? false : cold_unreadable(sc);
                got = k;
                break;
            }
            JoinFill f = {sc, k, t, open};
            Need need;
            if (!join_need(&f, where, &need) || !cold_charge(t, (uint64_t)need.nids * cold_descent(db, t))) continue;
            if (!cold_read(db, t, to, &need)) return cold_unreadable(sc);
            got = k;
        }
        if (got < 0) {
            if (!cold_give_way(sc, first)) return false;
            got = first;
        }
        open[got] = false;
        left--;
    }
    return true;
}
