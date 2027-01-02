#include "cold_int.h"
#include "btree.h"

#include "colindex.h"
#include "fts_cold.h"
#include "keymap.h"
#include "store.h"

#include <stdlib.h>
#include <string.h>

/* ---- joins ----
 *
 * A term `k.id = expression of one other source j` (ON or WHERE), once j
 * has few rows in memory, names the only rows of k that can join: the
 * expression's values. A LEFT JOIN's ON says nothing about the tables
 * before it, unless WHERE wants a row of the joined table. The search of an
 * fts5 table tells its rows at once, but if they are many (a frequent word),
 * the others go first where less than that many rows of theirs are read, and
 * only the hits that join these get rows of their own. */

/* The one source e reads, -1 for none (a constant), -2 for others or a
 * node that is not computed from its row alone. (A subquery, bound, tells
 * what it reads: r.ts = (SELECT max(ts) FROM r x WHERE x.sensor = s.code).) */
static int one_source(const SourceList *sl, const Expr *e) {
    if (!e || e->konst) return -1;
    if (e->kind == EX_COLUMN) return e->depth == 0 ? access_src_of_col(sl, e->col) : -1;
    if (e->kind == EX_SUBQUERY && !e->rown && e->sub) {
        const uint32_t r = access_reads(sl, e); /* (all of them: not known) */
        return !r ? -1 : r & (r - 1) || sl->n > 31 ? -2 : __builtin_ctz(r);
    }
    if (e->kind == EX_IN && e->sub && !e->rown && e->sub->ran && !e->sub->correlated) return one_source(sl, e->a); /* (one set for all rows) */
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

enum { FEW_KEYS = ROWS_FROM(1000) };

typedef struct JoinFill {
    Scan *sc;
    const Expr *where;
    int k;             /* the source to fill */
    const Table *t;    /* its table in the file */
    const bool *open;  /* per source: a stand-in still empty */
    struct KeyRows *rows; /* per source: its rows that a result can have (key_rows) */
    Index *make;       /* … an index whose data is too old: to be made if the table is read whole */
    bool few; /* only the keys of sources with at most FEW_KEYS rows count */
} JoinFill;

/* The rows of a source that pass the conditions on it, as far as they can
 * be tested. */
typedef struct KeyRows {
    int known; /* 1 + how many sources were open then (0: not known) */
    size_t n;
    const Row **row;
} KeyRows;

/* A term own = key: own an expression of k's columns (a column: col, the
 * rowid: the table's number of columns, else -1), key one of source j
 * (-1: a constant). */
typedef struct JoinKey {
    const Expr *own, *key;
    int col, coll, j;
} JoinKey;

static const KeyRows *passing(const JoinFill *f, int j);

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

/* The rows x's key comes from: those of source x->j that can be in a result.
 * A LEFT JOIN's that found none is a row of NULLs, of which coalesce(q, 3)
 * makes a key, too: row[n - 1] is NULL then. */
static const KeyRows *rows_of_key(const JoinFill *f, const JoinKey *x, size_t *n) {
    const KeyRows *k = passing(f, x->j);
    *n = k->n;
    if (f->sc->fills[x->j] && x->key->kind != EX_COLUMN) k->row[(*n)++] = NULL;
    return k;
}

/* The value of x's key now, as the comparison converts it. */
static bool key_now(EvalCtx *ctx, const JoinKey *x, bool rowid, Value *v) {
    if (!narrow_converted(ctx, x->key, rowid ? AFF_INTEGER : expr_affinity_of(x->own), v)) return false; /* (the join reports it) */
    *v = value_coll_key(ctx->arena, *v, x->coll);
    return true;
}

/* Is row r (of source j, in the wide row) one that no result has, by the
 * terms of w that read j alone? Errors are the join's to report. */
static bool ruled_out(const JoinFill *f, int j, const Expr *const *w, int n) {
    EvalCtx ctx = *f->sc->ctx;
    DbError scratch = {0};
    ctx.err = &scratch;
    for (int i = 0; i < n; i++) {
        Value v;
        if (!w[i]->konst && one_source(f->sc->sl, w[i]) == j && eval_expr(&ctx, w[i], &v) && value_truth(v) != 1) return true;
    }
    return false;
}

/* The terms that every row of a result fulfils that has a row of source j:
 * WHERE's, those of its own ON and of inner joins'. */
static int terms_on(const JoinFill *f, int j, const Expr **w) {
    const Scan *sc = f->sc;
    int n = narrow_terms(f->where, w, 0);
    for (int i = 1; i < sc->sl->n; i++) {
        if (i == j || !sc->fills[i]) n = narrow_terms(sc->items[i].on, w, n);
    }
    return n;
}

/* Values of both sides that are equal are the same key of a KeyMap. */
static bool same_kind(const Expr *a, const Expr *b) {
    return a->kind == EX_COLUMN && b->kind == EX_COLUMN && ((a->aff >= AFF_NUMERIC && b->aff >= AFF_NUMERIC) || (a->aff == AFF_TEXT && b->aff == AFF_TEXT));
}

/* Leaves those rows of source j whose side of the equality w is the other
 * one's for some row of source i. */
static void only_matching(const JoinFill *f, KeyRows *k, int j, const Expr *own, const Expr *key, int i) {
    enum { FEW = 4096 };
    Scan *sc = f->sc;
    const KeyRows *o = passing(f, i);
    if (o->n > FEW || o->n > k->n) return;
    KeyMap m;
    bool fresh;
    keymap_init(&m);
    const int kc = access_level_col(sc->sl, i, key), jc = access_level_col(sc->sl, j, own);
    for (size_t r = 0; r < o->n; r++) {
        const Value v = kc == sc->sl->src[i].t->ncols ? v_int(o->row[r]->rowid) : o->row[r]->vals[kc];
        if (v.type != VT_NULL) keymap_add(&m, &v, 1, &fresh);
    }
    size_t n = 0;
    for (size_t r = 0; r < k->n; r++) {
        const Value v = jc == sc->sl->src[j].t->ncols ? v_int(k->row[r]->rowid) : k->row[r]->vals[jc];
        if (v.type != VT_NULL && keymap_find(&m, &v, 1) != SIZE_MAX) k->row[n++] = k->row[r];
    }
    k->n = n;
    keymap_free(&m);
}

/* The rows of source j, which is there, that can be in a result: WHERE
 * p.org_id = 7 leaves few projects, whose tasks then are few, too. */
static const KeyRows *passing(const JoinFill *f, int j) {
    enum { MOST = 1 << 15 }; /* (more of them would not be looked up anyway) */
    KeyRows *k = &f->rows[j];
    Scan *sc = f->sc;
    int left = 1;
    for (int i = 0; i < sc->sl->n; i++) left += f->open[i];
    if (k->known == left) return k;
    const Table *t = sc->sl->src[j].t;
    const Expr *w[AND_TERMS];
    const int n = terms_on(f, j, w);
    k->known = left; /* (also while it is being found out: all rows then) */
    const uint32_t *led = sc->led == j + 1 ? sc->led_ix : NULL; /* (only these rows lead) */
    k->n = led ? sc->led_n : t->rows.len;
    k->row = arena_alloc_raw(sc->ctx->arena, sizeof *k->row * (k->n + 1));
    for (size_t i = 0; i < k->n; i++) k->row[i] = t->rows.items[led ? led[i] : i];
    if (k->n > MOST) return k;
    size_t m = 0;
    for (size_t i = 0; i < k->n; i++) {
        scan_fill(sc, j, k->row[i]);
        if (!ruled_out(f, j, w, n)) k->row[m++] = k->row[i];
    }
    k->n = m;
    for (int i = 0; i < n; i++) {
        if (w[i]->kind != EX_BINARY || w[i]->op != OP_EQ || w[i]->coll || !same_kind(w[i]->a, w[i]->b)) continue;
        const int a = one_source(sc->sl, w[i]->a), b = one_source(sc->sl, w[i]->b);
        if (a == j && b >= 0 && b != j && !f->open[b]) only_matching(f, k, j, w[i]->a, w[i]->b, b);
        else if (b == j && a >= 0 && a != j && !f->open[a]) only_matching(f, k, j, w[i]->b, w[i]->a, a);
    }
    return k;
}

/* Is w, a term on one source, not true for a row of NULLs? */
static bool rejects_null(const Expr *w) {
    const bool col = w->a && w->a->kind == EX_COLUMN;
    if (w->kind == EX_IN || w->kind == EX_BETWEEN || w->kind == EX_LIKE) return col && !w->negated;
    if (w->kind != EX_BINARY) return false;
    if (w->op == OP_ISNOT) return col && w->b->kind == EX_LITERAL && w->b->lit.type == VT_NULL;
    return w->op != OP_IS && w->op >= OP_EQ && w->op <= OP_GE && (col || w->b->kind == EX_COLUMN);
}

/* Does a subquery in e read the row? It knows the columns by their places in
 * the join's: such an e cannot move to a query of one table. */
static bool sub_reads_row(const SourceList *sl, const Expr *e) {
    if (!e || e->konst) return false;
    if (e->kind == EX_SUBQUERY && e->sub) return access_reads(sl, e) != 0;
    if (sub_reads_row(sl, e->a) || sub_reads_row(sl, e->b) || sub_reads_row(sl, e->c)) return true;
    for (int i = 0; i < e->nargs; i++) {
        if (sub_reads_row(sl, e->args[i])) return true;
    }
    return false;
}

/* The terms on k alone, as a query of that table has them. */
static Expr *own_expr(const JoinFill *f) {
    Scan *sc = f->sc;
    Arena *a = sc->ctx->arena;
    const Expr *w[AND_TERMS];
    const int k = f->k, n = terms_on(f, k, w);
    Expr *own = NULL;
    for (int i = 0; i < n; i++) {
        if (w[i]->konst || one_source(sc->sl, w[i]) != k || sub_reads_row(sc->sl, w[i]) || (sc->fills[k] && !rejects_null(w[i]))) continue;
        Expr *e = access_rebased(a, w[i], &sc->sl->src[k]), *and = own ? arena_alloc(a, sizeof *and) : e;
        if (own) *and = (Expr){.kind = EX_BINARY, .op = OP_AND, .a = own, .b = e, .off = e->off};
        own = and;
    }
    return own;
}

/* The rows of k by the terms on it alone, as a scan of that table finds
 * them. */
static bool own_terms(const JoinFill *f, bool lead, Need *need, bool *ok) {
    Scan *sc = f->sc;
    const int k = f->k;
    const Expr *own = own_expr(f);
    if (!own && !lead) return false;
    Scan *x = access_alone(sc, k);
    if (!lead) {
        const bool found = cold_find_need(x, f->t, own, need, ok) && *ok;
        if (!found && (need->make.k || need->make.xp)) f->make[k] = need->make;
        return found;
    }
    const uint64_t most = (uint64_t)sc->lead_rows;
    const bool rowid = sc->order_by == f->t->ncols || sc->order_by == f->t->ipk;
    x->first_rows = sc->lead_rows;
    x->last_rows = sc->last_rows;
    x->order_by = rowid ? -1 : sc->order_by;
    x->order_e = sc->order_e;
    x->order_coll = sc->order_coll;
    x->order_ties = sc->order_ties;
    x->order_rowid = rowid;
    if (!cold_find_need(x, f->t, own, need, ok) || !*ok || need->ends) {
        if (need->make.k || need->make.xp) f->make[k] = need->make;
        return false;
    }
    if (need->ids && sc->sl->n == 1 && !need->part && (uint64_t)need->nids > most * 4) return false; /* (all that WHERE lets pass) */
    if (need->ids) return sc->lead_all = !need->part, true;
    sc->lead_all = need->n < most || need->n == f->t->root_rows;
    if (sc->lead_all) return true;
    if (!rowid) { /* (a range of rowids, in another order: all of it) */
        sc->lead_all = true;
        return need->n < (sc->sl->n == 1 ? most * 4 : f->t->root_rows / 16);
    }
    if (sc->last_rows) need->from += need->n - most; /* (not all of a range) */
    need->n = most;
    return true;
}

/* The equality of a column of k with something of another source that is
 * there, whose rows are the fewest, none that an index could look up; false:
 * there is none, or they are many. */
static bool fewest_keys(const JoinFill *f, JoinKey *key) {
    enum { MOST = 4096 };
    const Scan *sc = f->sc;
    size_t least = MOST + 1;
    for (int i = 0; i < sc->sl->n; i++) { /* (0: WHERE; else as join_need) */
        if (i && (i < f->k || (i != f->k && sc->fills[i]))) continue;
        const Expr *w = i ? sc->items[i].on : f->where;
        JoinKey x[AND_TERMS];
        const int n = w ? join_keys(f, w, x) : 0;
        for (int j = 0; j < n; j++) {
            if (x[j].col < 0 || x[j].j < 0) continue;
            const size_t rows = passing(f, x[j].j)->n;
            if (rows < least) least = rows, *key = x[j];
        }
    }
    return least <= MOST;
}

/* Their values; false: one fails (the join reports it). */
static bool key_values(const JoinFill *f, const JoinKey *x, KeyMap *m) {
    Scan *sc = f->sc;
    size_t n;
    const KeyRows *r = rows_of_key(f, x, &n);
    const bool rowid = x->col == f->t->ncols || x->col == f->t->ipk;
    bool ok = true, fresh;
    for (size_t i = 0; i < n && ok; i++) {
        Value v;
        scan_fill(sc, x->j, r->row[i]);
        ok = key_now(sc->ctx, x, rowid, &v);
        if (ok && v.type != VT_NULL) keymap_add(m, &v, 1, &fresh);
    }
    return ok;
}

/* … or, when no index tells them, as a pass through the table finds them
 * that keeps none of its rows: few, so that they are read by their rowids,
 * and other tables looked up for them. Also by a column that is equal to one
 * of a table with few rows. */
static bool own_scanned(const JoinFill *f, uint64_t most, Need *need) {
    Scan *sc = f->sc;
    Db *db = sc->ctx->db;
    Table *to = sc->sl->src[f->k].t, *t = to->origin;
    if (db->plan || to->matched || t->part || !cold_stream_pays(db, t)) return false;
    Expr *own = own_expr(f);
    JoinKey key = {0};
    KeyMap keys;
    const bool keyed = fewest_keys(f, &key) && !sub_reads_row(sc->sl, key.own);
    if (!own && !keyed) return false;
    keymap_init(&keys);
    const bool known = !keyed || key_values(f, &key, &keys);
    if (!known || (keyed && !keys.len)) { /* (no key: no row) */
        keymap_free(&keys);
        need->ids = arena_alloc(sc->ctx->arena, sizeof *need->ids);
        return known;
    }
    Scan *x = access_alone(sc, f->k);
    Select *q = arena_alloc(sc->ctx->arena, sizeof *q);
    DbError scratch = {0};
    q->where = own;
    if (keyed) { /* (that the column is read) */
        q->cols = arena_alloc(sc->ctx->arena, sizeof *q->cols);
        q->cols[0].e = access_rebased(sc->ctx->arena, key.own, &sc->sl->src[f->k]);
        q->ncols = 1;
    }
    x->ctx->sel = q;
    x->ctx->err = &scratch;
    x->can_stream = x->any_order = true;
    cold_charge(t, t->root_rows / 2);
    VEC(int64_t) ids = {0};
    bool ok = cold_stream_start(x, t, to, 0, t->root_rows), few = true;
    while (ok && few && scan_next(x, &ok)) {
        Value v = v_int(1);
        ok = !own || eval_expr(x->ctx, own, &v);
        bool pass = ok && value_truth(v) == 1;
        if (pass && keyed) {
            v = key.col == t->ncols ? v_int(x->ctx->rowid) : x->ctx->row[key.col];
            v = value_coll_key(x->ctx->arena, v, key.coll);
            pass = v.type != VT_NULL && keymap_find(&keys, &v, 1) != SIZE_MAX;
        }
        if (pass) vec_push(&ids, x->ctx->rowid);
        few = ids.len <= most; /* (how many were seen is not known: simple terms drop rows as they are read) */
    }
    cold_stream_end(to);
    ok = ok && few;
    if (ok) {
        int64_t *at = arena_alloc_raw(sc->ctx->arena, sizeof *at * (ids.len + 1));
        if (ids.len) memcpy(at, ids.items, sizeof *at * ids.len);
        need->ids = at;
        need->nids = cold_unique_ids(at, ids.len);
    }
    vec_free(&ids);
    keymap_free(&keys);
    return ok;
}

bool cold_scanned(Scan *sc, const Expr *where, int k, Need *need) {
    const JoinFill f = {.sc = sc, .where = where, .k = k, .t = sc->sl->src[k].t->origin, .open = &(bool){true}};
    const Expr *own = own_expr(&f);
    /* (what is asked for each of them takes longer than to look it up) */
    return own && cold_share(sc->ctx, sc->sl->src[k].t, own) < 0.0625 && own_scanned(&f, f.t->root_rows / 8, need);
}

/* … (a constant's: *n is 1); false: too many to look up a value of each. */
static bool key_rows(const JoinFill *f, const JoinKey *x, const Row *const **row, size_t *n) {
    const KeyRows *k = x->j >= 0 ? rows_of_key(f, x, n) : NULL;
    if (!k) *n = 1;
    *row = k ? k->row : NULL;
    return *n * cold_descent(f->sc->ctx->db, f->t) <= f->t->root_rows;
}

static bool by_rowid(const JoinFill *f, const JoinKey *x, Need *need) {
    Scan *sc = f->sc;
    size_t n, m = 0;
    const Row *const *row;
    if (!key_rows(f, x, &row, &n)) return false;
    int64_t *ids = arena_alloc_raw(sc->ctx->arena, sizeof *ids * (n + 1));
    for (size_t i = 0; i < n; i++) {
        if (row) scan_fill(sc, x->j, row[i]);
        Value v;
        if (!key_now(sc->ctx, x, true, &v)) return false;
        v = apply_affinity(sc->ctx->arena, v, AFF_NUMERIC); /* (3.0 is rowid 3) */
        if (v.type == VT_INT) ids[m++] = v.u.i;
    }
    need->ids = ids;
    need->nids = cold_unique_ids(ids, m);
    return true;
}

/* The rows of k whose items 0 and 1 (NULL: any) in index ix have the values
 * of their keys for some row of the keys' source. */
static bool by_index(const JoinFill *f, const Index *ix, const JoinKey *x, const JoinKey *y, Need *need) {
    Scan *sc = f->sc;
    EvalCtx *ctx = sc->ctx;
    const JoinKey *of = x->j >= 0 || !y ? x : y;
    const int j = of->j;
    size_t n, m = 0;
    const Row *const *row;
    ColdIndex c;
    const bool star = sc->star_src == f->k + 1; /* (whose rows can pass by, instead) */
    if (!key_rows(f, of, &row, &n) || (star && j >= 0 && n >= table_rows(sc->sl->src[j].t)) || !cold_index_open(ctx->db, f->t, ix, &c)) return false;
    KeyPair *p = arena_alloc_raw(ctx->arena, sizeof *p * (n + 1));
    for (size_t i = 0; i < n; i++) {
        if (row) scan_fill(sc, j, row[i]);
        Value *v = arena_alloc_raw(ctx->arena, sizeof *v * 2);
        if (!key_now(ctx, x, false, &v[0]) || (y && !key_now(ctx, y, false, &v[1]))) return false;
        if (v[0].type != VT_NULL && (!y || v[1].type != VT_NULL)) p[m++] = ix_pair(&v[0], y ? &v[1] : NULL);
    }
    /* (a key's rows may lie close to each other) */
    enum { PASS = 16 }; /* a row found by its rowid takes as long as this many that pass by */
    const uint64_t worth = cold_index_most(ctx->db, f->t), most = star && worth > f->t->root_rows / PASS ? f->t->root_rows / PASS : worth, wide = star ? 0 : most < f->t->root_rows / 32 ? most * 8 : f->t->root_rows / 4;
    uint64_t total;
    if (!cold_index_count(&c, ctx->arena, p, ix_pairs_sort(p, (int)m), wide > most ? wide : most, &total)) return false;
    if (cold_from_entries(sc, f->k, f->t, &c, need)) return true;
    if (cold_index_ids(&c, ctx->arena, need)) {
        if ((uint64_t)(need->nids - need->near) <= most) return true;
        *need = (Need){0};
        return false;
    }
    if (cold_index_old(&c)) f->make[f->k] = *ix;
    return false;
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
    int n = join_keys(f, w, x), few = 0;
    for (int i = 0; i < n && f->few; i++) {
        if (x[i].j < 0 || passing(f, x[i].j)->n <= FEW_KEYS) x[few++] = x[i];
    }
    if (f->few) n = few;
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

static bool need_by(const JoinFill *f, const Expr *where, Need *need) {
    memset(need, 0, sizeof *need);
    if (where_term(f, where, need)) return true;
    for (int j = f->k ? f->k : 1; j < f->sc->sl->n; j++) {
        const FromItem *it = &f->sc->items[j];
        if ((j == f->k || !f->sc->fills[j]) && join_term(f, it->on, need)) return true;
    }
    return false;
}

/* … by the keys of a source with few rows, if there is one. */
static bool join_need(const JoinFill *f, const Expr *where, Need *need) {
    JoinFill by_few = *f;
    by_few.few = true;
    return need_by(&by_few, where, need) || need_by(f, where, need);
}

/* The smallest of the tables still open; some: of those whose own terms were
 * not tried by a scan yet. -1: none. */
static int smallest(const Scan *sc, const bool *open, const bool *tried) {
    int least = -1;
    for (int k = 0; k < sc->sl->n; k++) {
        if (!open[k] || (tried && (tried[k] || sc->sl->src[k].t->matched))) continue;
        if (least < 0 || sc->sl->src[k].t->origin->root_rows < sc->sl->src[least].t->origin->root_rows) least = k;
    }
    return least;
}

/* Does an index find few rows of another table than k for the conditions on
 * it? The join then begins there. */
static bool begins_elsewhere(Scan *sc, const Expr *where, int k, const bool *open, KeyRows *rows, Index *make) {
    enum { FEW = 64 };
    for (int j = 0; j < sc->sl->n; j++) {
        const Table *to = sc->sl->src[j].t;
        if (j == k || !open[j] || sc->fills[j] || to->matched) continue;
        const JoinFill f = {sc, where, j, to->origin, open, rows, make, false};
        Need need = {0};
        bool ok = true;
        if (own_terms(&f, false, &need, &ok) && ok && (need.ids ? (uint64_t)need.nids : need.n) <= FEW) return true;
    }
    return false;
}

/* Has a table that every row of the result has a row of none that passes the
 * conditions on it? */
static bool no_result(const JoinFill *f) {
    enum { FEW = 1024 }; /* (it is not worth a look at more) */
    const Scan *sc = f->sc;
    for (int j = 0; j < sc->sl->n && !sc->rj; j++) {
        if (!f->open[j] && !sc->fills[j] && !sc->sl->src[j].lateral && sc->sl->src[j].t->rows.len <= FEW && !passing(f, j)->n) return true;
    }
    return false;
}

/* Which columns of source k the query reads (all is bound): a stand-in needs
 * no others. NULL: all of them. */
static const bool *columns_read(const Scan *sc, int k) {
    const Source *s = &sc->sl->src[k];
    if (!sc->ctx->sel || !s->used) return NULL;
    bool *want = arena_alloc(sc->ctx->arena, sizeof *want * (size_t)(s->t->ncols + 1));
    for (int c = 0; c < s->t->ncols; c++) {
        want[c] = s->used[c] || c == s->t->ipk;
        if (want[c] && s->t->cols[c].gen_sql) return NULL; /* (made of others) */
    }
    return want;
}

/* The only pass through table t that this process may need, for a query that
 * leaves its vectors alone, which are most of it: a stand-in with the columns
 * read, not the table as a whole. */
static bool fill_narrow(Scan *sc, int k, Table *t, bool *ok) {
    Db *db = sc->ctx->db;
    const Need all = {.n = t->root_rows, .want = columns_read(sc, k)};
    if (!all.want || t->part || t->fts || !cold_stream_pays(db, t)) return false;
    uint64_t row = 0, unread = 0;
    if (sc->star_src && t->root_rows > LARGE_TABLE_ROWS) { /* (what the lookups read: few columns) */
        cold_charge(t, t->root_rows);
        *ok = cold_read(db, t, sc->sl->src[k].t, &all);
        return true;
    }
    for (int c = 0; c < t->ncols; c++) unread += all.want[c] ? 0 : (uint64_t)t->cols[c].vec_dims * sizeof(float);
    if (!unread || !bt_row_bytes(db->pager, t->root, &row) || unread < row / 2) return false;
    cold_charge(t, t->root_rows);
    *ok = cold_read(db, t, sc->sl->src[k].t, &all);
    return true;
}

/* The rows of f's table within the distance that its own terms allow, by the
 * index in the file. */
static bool fill_near(const JoinFill *f) {
    const Table *to = f->sc->sl->src[f->k].t;
    const Expr *own = f->open[f->k] && !f->sc->fills[f->k] && !to->matched && !to->origin->part ? own_expr(f) : NULL;
    return own && cold_near(f->sc->ctx, &f->sc->sl->src[f->k], &f->sc->items[f->k], own, 0);
}

/* What the open sources' searches for words find, before their rows are read;
 * returns how many of another table's rows are few besides (their keys: a
 * frequent word's rows are then read for those alone). */
static uint64_t find_hits(Scan *sc, const Expr *where, const bool *open, FtsFound *hits) {
    uint64_t few = FEW_KEYS;
    for (int k = 0; k < sc->sl->n; k++) {
        Table *to = sc->sl->src[k].t;
        if (!open[k] || !to->matched) continue;
        if (!hits[k].m) fts_cold_find(sc, to->origin, to, where, &hits[k]);
        if (hits[k].ix && hits[k].there && hits[k].n / 2 > few) few = hits[k].n / 2;
    }
    return few;
}

static bool fill_hits(const JoinFill *f, const FtsFound *h, bool *ok) {
    Table *to = f->sc->sl->src[f->k].t;
    Need keys = {0};
    const bool some = h->ix && h->n > FEW_KEYS && join_need(f, f->where, &keys) && keys.ids && (size_t)keys.nids < h->n / 2;
    return h->ix && fts_cold_rows(f->sc, f->k, to->origin, to, h, some ? &keys : NULL, ok);
}

/* Stand-ins are filled as soon as a term names their rows. When none can be,
 * a table's own terms may find few by a scan, the smallest table's first;
 * else the smallest one is read whole. */
bool cold_fill_join(Scan *sc, const Expr *where) {
    Db *db = sc->ctx->db;
    if (!bind_unrun(sc->ctx)) return false;
    int n = sc->sl->n, left = 0;
    bool *open = arena_alloc(sc->ctx->arena, sizeof(bool) * (size_t)n);
    KeyRows *rows = arena_alloc(sc->ctx->arena, sizeof *rows * (size_t)n);
    Index *make = arena_alloc(sc->ctx->arena, sizeof *make * (size_t)n);
    for (int k = 0; k < n; k++) {
        Table *to = sc->sl->src[k].t;
        cold_stream_anew(to);
        left += open[k] = to->origin && !to->cold_work;
        if (!open[k] || !cold_over(to->origin)) continue;
        if (!cold_give_way(sc, k)) return false;
        open[k] = false, left--;
    }
    access_drop_right(sc, where);
    if (left && access_reorders(sc)) access_drop_fills(sc, where);
    if (sc->lead) { /* that one first: the others are looked up for its rows */
        const int k = sc->lead - 1;
        Table *to = sc->sl->src[k].t, *t = to->origin;
        const JoinFill f = {sc, where, k, t, open, rows, make, false};
        Need need = {0};
        bool ok = true;
        const bool some = open[k] && !sc->rj && !sc->fills[k] && !to->matched && !(sc->lead_more && begins_elsewhere(sc, where, k, open, rows, make)) &&
                          own_terms(&f, true, &need, &ok);
        if (!ok) return cold_unreadable(sc);
        if (some && cold_charge(t, cold_cost(db, t, &need))) {
            need.want = columns_read(sc, k);
            if (!cold_read(db, t, to, &need)) return cold_unreadable(sc);
            open[k] = false;
            left--;
        } else {
            sc->lead = 0;
            if (sc->lead_only) return true;
        }
    }
    for (int k = 0; sc->rj && k < n; k++) { /* RIGHT / FULL JOIN: every row of every item */
        if (open[k] && !cold_give_way(sc, k)) return false;
        if (open[k]) open[k] = false, left--;
    }
    bool *tried = arena_alloc(sc->ctx->arena, sizeof *tried * (size_t)n), *near = arena_alloc(sc->ctx->arena, sizeof *near * (size_t)n);
    FtsFound *hits = arena_alloc(sc->ctx->arena, sizeof *hits * (size_t)n);
    while (left) {
        int got = -1;
        const uint64_t few = find_hits(sc, where, open, hits);
        const bool none = no_result(&(JoinFill){sc, where, 0, NULL, open, rows, make, false});
        /* (those with few rows first: the others may be looked up for theirs; then a
         * search with many hits) */
        for (int i = 0; i < 3 * n && got < 0; i++) {
            const int k = i % n, round = i / n;
            if (!open[k] || (sc->sl->src[k].t->matched ? round == 0 && few > FEW_KEYS : round == 1)) continue;
            Table *to = sc->sl->src[k].t, *t = to->origin;
            if (none && !to->matched) {
                const Need nothing = {.ids = arena_alloc(sc->ctx->arena, sizeof(int64_t))};
                if (!cold_read(db, t, to, &nothing)) return cold_unreadable(sc);
                got = k;
                break;
            }
            if (to->matched) {
                bool ok = true;
                if (!fill_hits(&(JoinFill){sc, where, k, t, open, rows, make, false}, &hits[k], &ok) && !(ok && cold_give_way(sc, k))) return ok ? false : cold_unreadable(sc);
                got = k;
                break;
            }
            const JoinFill f = {sc, where, k, t, open, rows, make, false};
            Need need = {0}, keys = {0};
            bool ok = true;
            const bool own = own_terms(&f, false, &need, &ok);
            if (!ok) return cold_unreadable(sc);
            if ((!own || cold_cost(db, t, &need) > FEW_KEYS) && join_need(&f, where, &keys)) {
                if (!own || cold_cost(db, t, &keys) < cold_cost(db, t, &need)) need = keys;
            } else if (!own || (!need.ids && need.n > t->root_rows / 4)) {
                /* (a pass through a small table is less than a frequent word's rows) */
                if (round || few == FEW_KEYS || t->root_rows > few || tried[k]) continue;
                const Expr *terms = own_expr(&f);
                tried[k] = true;
                if (!terms || !(cold_share(sc->ctx, to, terms) < 0.125)) continue;
                if (make[k].k || make[k].xp || !own_scanned(&f, cold_index_most(db, t), &need)) {
                    if (!cold_give_way(sc, k)) return false;
                    got = k;
                    break;
                }
            }
            const uint64_t cost = cold_cost(db, t, &need);
            if (!round && cost > few) continue;
            if (cost > t->root_rows / 32 && !near[k]) { /* (a search costs about as much) */
                near[k] = true;
                if (fill_near(&f)) {
                    got = k;
                    break;
                }
            }
            if (!cold_charge(t, cost)) {
                if (round || t->root_rows > few) continue;
                if (!cold_give_way(sc, k)) return false; /* (small, and read often enough) */
            } else {
                need.want = columns_read(sc, k);
                if (!cold_read(db, t, to, &need)) return cold_unreadable(sc);
            }
            got = k;
        }
        for (int k = 0; k < n && got < 0; k++) {
            if (!near[k] && fill_near(&(JoinFill){sc, where, k, sc->sl->src[k].t->origin, open, rows, make, false})) got = k;
        }
        for (int k; got < 0 && (k = smallest(sc, open, tried)) >= 0;) {
            Table *to = sc->sl->src[k].t, *t = to->origin;
            const JoinFill f = {sc, where, k, t, open, rows, make, false};
            Need need = {0};
            tried[k] = true;
            if (sc->star_src == k + 1) continue; /* (its rows pass by once, for the join itself) */
            if (make[k].k || make[k].xp || !own_scanned(&f, cold_index_most(db, t), &need)) continue;
            need.want = columns_read(sc, k);
            if (!cold_read(db, t, to, &need)) return cold_unreadable(sc);
            got = k;
        }
        if (got < 0) {
            const int first = smallest(sc, open, NULL);
            const Table *was = sc->sl->src[first].t;
            bool ok = true;
            sc->star_left = left == 1 && sc->star_src == first + 1;
            if (sc->star_left) return true;
            if (!fill_narrow(sc, first, was->origin, &ok) && !cold_give_way(sc, first)) return false;
            if (!ok) return cold_unreadable(sc);
            const Index *ix = &make[first];
            if ((ix->k || ix->xp) && was != sc->sl->src[first].t && !db_shares(db) && !db->in_txn) cold_make_index(db, sc->sl->src[first].t, ix);
            got = first;
        }
        open[got] = false;
        left--;
        for (int k = 0; k < n; k++) { /* (another pass, by its keys?) */
            JoinKey key = {0};
            if (open[k] && tried[k]) tried[k] = !fewest_keys(&(JoinFill){sc, where, k, sc->sl->src[k].t->origin, open, rows, make, false}, &key) || key.j != got;
        }
    }
    return true;
}
