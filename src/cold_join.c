#include "cold_int.h"

#include "colindex.h"
#include "fts_cold.h"
#include "store.h"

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

/* The rows of k whose column col equals key for some row of source j
 * (j < 0: key is a constant): by the values the key takes over j's rows. */
static bool key_values(const JoinFill *f, int j, const Expr *c, bool rowid, const Expr *key, Need *need) {
    Scan *sc = f->sc;
    EvalCtx *ctx = sc->ctx;
    const Table *from = j >= 0 ? sc->sl->src[j].t : NULL;
    size_t n = from ? from->rows.len : 1;
    if (n * cold_descent(ctx->db, f->t) > f->t->root_rows) return false;
    /* what the comparison converts (as access.c eq_term) */
    int fa = rowid ? AFF_INTEGER : c->aff;
    int fb = key->kind == EX_COLUMN ? key->aff : key->kind == EX_CAST ? key->cast_aff : -1;
    bool num_a = fa >= AFF_NUMERIC, num_b = fb >= AFF_NUMERIC;
    if ((num_b && !num_a) || (fa == -1 && fb == AFF_TEXT)) return false; /* the column's side */
    int64_t *ids = arena_alloc_raw(ctx->arena, sizeof *ids * (n + 1));
    KeyRange *r = rowid ? NULL : arena_alloc_raw(ctx->arena, sizeof *r * (n + 1));
    size_t m = 0;
    for (size_t i = 0; i < n; i++) {
        if (from) scan_fill(sc, j, from->rows.items[i]);
        Value v;
        DbError *saved = ctx->err, scratch = {0};
        ctx->err = &scratch;
        bool ok = eval_expr(ctx, key, &v);
        ctx->err = saved;
        if (!ok) return false; /* (the join reports it) */
        if (num_a) v = apply_affinity(ctx->arena, v, AFF_NUMERIC);
        else if (fa == AFF_TEXT && fb == -1) v = apply_affinity(ctx->arena, v, AFF_TEXT);
        if (v.type == VT_NULL) continue;
        if (r) ids[m++] = (int64_t)colidx_prefix(v);
        else if (v.type == VT_INT) ids[m++] = v.u.i;
    }
    m = (size_t)cold_unique_ids(ids, m);
    if (!r) {
        need->ids = ids;
        need->nids = (int)m;
        return true;
    }
    for (size_t i = 0; i < m; i++) r[i].lo = r[i].hi = (uint64_t)ids[i];
    bool missing;
    return cold_index_rows(ctx->db, ctx->arena, f->t, access_level_col(sc->sl, f->k, c), r, (int)m, need, &missing);
}

static bool join_term(const JoinFill *f, const Expr *w, Need *need) {
    if (!w || w->kind != EX_BINARY) return false;
    if (w->op == OP_AND) return join_term(f, w->a, need) || join_term(f, w->b, need);
    if (w->op != OP_EQ || w->coll) return false;
    const SourceList *sl = f->sc->sl;
    for (int side = 0; side < 2; side++) {
        const Expr *c = side ? w->b : w->a, *key = side ? w->a : w->b;
        int col = access_level_col(sl, f->k, c);
        bool rowid = col == f->t->ncols || col == f->t->ipk;
        if (col < 0 || (!rowid && !colidx_of(f->t, col))) continue;
        int j = one_source(sl, key);
        if (j == -2 || j == f->k || (j >= 0 && (f->open[j] || sl->src[j].lateral))) continue;
        if (key_values(f, j, c, rowid, key, need)) return true;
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
