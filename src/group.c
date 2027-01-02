/* GROUP BY and aggregates. */
#include "select_int.h"
#include "cold.h"
#include "fold_int.h"
#include "colindex.h"

#include <string.h>

/* e reads no column of the query's tables (a constant for the planner). */
static bool no_columns(const Expr *e) {
    if (!e) return true;
    if (e->kind == EX_COLUMN || e->sub) return false;
    if (!no_columns(e->a) || !no_columns(e->b) || !no_columns(e->c)) return false;
    for (int i = 0; i < e->nargs; i++) {
        if (!no_columns(e->args[i])) return false;
    }
    return true;
}

/* The column (≥ 0, or -1 the rowid) of e when it is a plain column of the
 * one table; -2 otherwise. */
static int plain_col(const Expr *e, const Table *t) {
    if (e->kind != EX_COLUMN || e->depth != 0) return -2;
    return e->col < 0 || e->col == t->ipk ? -1 : e->col;
}

/* Column c is the rowid or leads an index or key of t. */
static bool col_indexed(const Table *t, int c) {
    if (c < 0) return true;
    for (size_t i = 0; i < t->keys.len; i++) {
        if (t->keys.items[i].cols[0] == c) return true;
    }
    for (size_t i = 0; i < t->indexes.len; i++) {
        if (t->indexes.items[i].cols[0] == c) return true;
    }
    return false;
}

/* WHERE's AND chain, per column (index c + 1, 0 = the rowid): bit 1 an
 * equality or IN list, 2 a lower bound, 4 an upper bound against values
 * that read no column. */
static void where_bounds(const Expr *w, const Table *t, uint8_t *b) {
    if (!w) return;
    if (w->kind == EX_BINARY && w->op == OP_AND) {
        where_bounds(w->a, t, b);
        where_bounds(w->b, t, b);
        return;
    }
    if (w->kind == EX_IN && !w->negated && !w->sub) {
        int c = plain_col(w->a, t);
        bool k = true;
        for (int i = 0; i < w->nargs && k; i++) k = no_columns(w->args[i]);
        if (c >= -1 && k) b[c + 1] |= 1;
        return;
    }
    if (w->kind == EX_BETWEEN && !w->negated) {
        int c = plain_col(w->a, t);
        if (c >= -1 && no_columns(w->b) && no_columns(w->c)) b[c + 1] |= 6;
        return;
    }
    if (w->kind != EX_BINARY) return;
    int op = w->op, c = plain_col(w->a, t);
    const Expr *k = w->b;
    if (c < -1) { /* constant op column */
        c = plain_col(w->b, t);
        k = w->a;
        op = op == OP_LT ? OP_GT : op == OP_GT ? OP_LT : op == OP_LE ? OP_GE : op == OP_GE ? OP_LE : op;
    }
    if (c < -1 || !no_columns(k)) return;
    if (op == OP_EQ) b[c + 1] |= 1;
    else if (op == OP_GT || op == OP_GE) b[c + 1] |= 2;
    else if (op == OP_LT || op == OP_LE) b[c + 1] |= 4;
}

/* Whether SQLite would group by walking an index (or the rowid) instead
 * of sorting: one table, GROUP BY one of its columns that is the rowid or
 * leads an index or key. Without statistics SQLite takes WHERE's
 * equality, IN or two-sided range on an indexed column (or the rowid)
 * over that walk (seen with 3.53 at 100 to 100k rows; a one-sided range
 * loses to it): then the groups come from a sorter, unless that column
 * is the GROUP BY column. */
static bool group_by_index(const Select *s, const SourceList *sl, Arena *a) {
    if (sl->n != 1 || s->ngroup != 1) return false;
    const Expr *g = s->group[0];
    if (g->kind != EX_COLUMN || g->depth != 0) return false;
    const Table *t = sl->src[0].t;
    int gc = plain_col(g, t);
    if (gc < -1 || !col_indexed(t, gc)) return false;
    uint8_t *b = arena_alloc(a, (size_t)t->ncols + 1);
    where_bounds(s->where, t, b);
    if ((b[gc + 1] & 1) || (b[gc + 1] & 6) == 6) return true;
    for (int c = -1; c < t->ncols; c++) {
        if (c != gc && ((b[c + 1] & 1) || (b[c + 1] & 6) == 6) && col_indexed(t, c)) return false;
    }
    return true;
}

/* SQLite sorts the rows into groups, so groups come out in ascending
 * GROUP BY order (NULLs first) when nothing else orders them; or it reads
 * the rows in the order of an index that keeps the groups together, whose
 * order they have then (o). Its sorter takes the directions from as many
 * terms of ORDER BY: ties of `GROUP BY k ORDER BY count(*) DESC` come last
 * k first. With window functions, the window that is done first takes the
 * place of ORDER BY. */
static const Value *group_key(const void *ud, uint32_t at) { return ((const Group *)ud)[at].key; }

static void sort_groups(GroupScan *g, const GroupOrder *o, const WindowSpec *w) {
    const size_t n = g->groups.len;
    const Select *s = g->s;
    const int nkeys = s->ngroup;
    bool *desc = NULL;
    int *coll = NULL;
    if (o ? o->odd : (w ? w->npart + w->norder : s->norder) == nkeys) {
        desc = xmalloc(sizeof *desc * (size_t)nkeys);
        coll = xmalloc(sizeof *coll * (size_t)nkeys);
        for (int i = 0; i < nkeys; i++) {
            desc[i] = o ? o->desc[i] : !w ? s->order[i].desc : i >= w->npart && w->order[i - w->npart].desc;
            coll[i] = g->coll ? g->coll[o ? o->term[i] : i] : 0;
        }
    }
    KeyAt *a = xmalloc(sizeof *a * n);
    for (size_t i = 0; i < n; i++) a[i].at = (uint32_t)i;
    key_sort(&(KeySort){.vals = group_key, .ud = g->groups.items, .col = desc && o ? o->term : NULL, .n = nkeys, .coll = desc ? coll : g->coll, .desc = desc}, a, n, false);
    Group *was = xmalloc(sizeof *was * n);
    memcpy(was, g->groups.items, sizeof *was * n);
    for (size_t i = 0; i < n; i++) g->groups.items[i] = was[a[i].at];
    free(was);
    free(a);
    free(desc);
    free(coll);
}

/* All aggregates are min() or max() of the rowid. */
static bool rowid_ends(Expr *const *calls, const AggKind *kinds, int n, int ipk) {
    for (int i = 0; i < n; i++) {
        const Expr *x = calls[i]->nargs == 1 ? calls[i]->args[0] : NULL;
        if ((kinds[i] != AGG_MIN && kinds[i] != AGG_MAX) || !x || x->kind != EX_COLUMN || x->depth != 0 ||
            (x->col != -1 && x->col != ipk)) {
            return false;
        }
    }
    return n > 0;
}

/* A column of the query's tables read outside aggregate calls, other than
 * the GROUP BY columns. */
static bool bare_column(const Expr *e, const Select *s) {
    if (!e || aggregate_kind(e) != AGG_NONE) return false;
    if (e->kind == EX_COLUMN && e->depth == 0) {
        for (int i = 0; i < s->ngroup; i++) {
            if (s->group[i]->kind == EX_COLUMN && s->group[i]->depth == 0 && s->group[i]->col == e->col) return false;
        }
        return true;
    }
    if (e->kind == EX_STAR || e->sub) return true;
    for (int i = 0; i < s->ngroup && e->kind != EX_COLUMN; i++) {
        if (s->group[i]->kind != EX_COLUMN && expr_same(e, s->group[i])) return false;
    }
    if (bare_column(e->a, s) || bare_column(e->b, s) || bare_column(e->c, s)) return true;
    for (int i = 0; i < e->nargs; i++) {
        if (bare_column(e->args[i], s)) return true;
    }
    return false;
}

static bool reads_bare(const Select *s, const ResultCol *rcs, int ncols, const int *ref) {
    bool bare = bare_column(s->having, s);
    for (int i = 0; i < ncols; i++) bare = bare || bare_column(rcs[i].e, s);
    for (int i = 0; i < s->norder; i++) bare = bare || (ref[i] < 0 && bare_column(s->order[i].e, s));
    return bare;
}

int group_columns_upto(const Expr *e, int all) {
    if (!e || aggregate_kind(e) != AGG_NONE) return 0;
    if (e->kind == EX_STAR || e->kind == EX_MATCH || e->kind == EX_FTS_AUX || e->sub || e->win) return all;
    if (e->kind == EX_COLUMN) return e->depth || e->col < 0 ? 0 : e->col + 1;
    int n = group_columns_upto(e->a, all);
    for (int i = -2; i < e->nargs; i++) {
        const int m = group_columns_upto(i == -2 ? e->b : i == -1 ? e->c : e->args[i], all);
        if (m > n) n = m;
    }
    return n;
}

static int reads_upto(const Select *s, const ResultCol *rcs, int ncols, const int *ref, int all) {
    int n = group_columns_upto(s->having, all);
    for (int i = 0; i < ncols + s->norder; i++) {
        const int m = i < ncols ? group_columns_upto(rcs[i].e, all) : ref[i - ncols] < 0 ? group_columns_upto(s->order[i - ncols].e, all) : 0;
        if (m > n) n = m;
    }
    return n;
}

/* A term of w gives column x one value or a list of them: SQLite does not
 * look for an end of x's index then. */
static bool gives_value(const Expr *w, const Expr *x) {
    if (!w) return false;
    if (w->kind == EX_BINARY && w->op == OP_AND) return gives_value(w->a, x) || gives_value(w->b, x);
    if (w->kind != EX_IN && (w->kind != EX_BINARY || (w->op != OP_EQ && w->op != OP_IS))) return false;
    const Expr *a = w->a, *b = w->kind == EX_IN ? w->a : w->b;
    return !w->negated && ((a->kind == EX_COLUMN && !a->depth && a->col == x->col) || (b->kind == EX_COLUMN && !b->depth && b->col == x->col));
}

/* An index on t's column col goes down: max() finds the first row with the
 * greatest value at its start, as a scan of the rows does. */
static bool goes_down(const Table *t, int col) {
    for (size_t k = 0; k < t->indexes.len; k++) {
        const TableKey *ix = &t->indexes.items[k];
        if (ix->desc && ix->desc[0] && ix->cols[0] == col) return true;
    }
    return false;
}

/* The rows that an index of our own found in the order in which SQLite, which
 * has none, goes through the newest index on x: equal values show it. */
static bool as_walked(Scan *sc, const Expr *x, bool back) {
    const Table *t = sc->sl->src[0].t;
    if (!sc->by_own || !sc->ix || t->rows.len >= LARGE_TABLE_ROWS || x->kind != EX_COLUMN || x->depth) return false;
    const TableKey *k = NULL;
    for (size_t i = 0; i < t->indexes.len; i++) {
        const TableKey *o = &t->indexes.items[i];
        if (o->cols[0] == x->col && key_coll(t, o, 0) == expr_collation(x) && (!k || o->seq > k->seq)) k = o;
    }
    if (!k) return false;
    scan_by_key(sc, k);
    if (back) scan_reverse(sc);
    return true;
}

/* The only aggregate is min() or max() of a column whose order the scan
 * can follow (the rowid, or an index; no index narrowed it for WHERE, or
 * the same one with a range): as in SQLite, the scan goes in that order
 * (max: backwards), and the first row with a value is the answer. That
 * also decides which of several equal rows gives the other columns (bare),
 * so the index is made then; else only one that is there is used, and
 * WHERE is left to the faster ways of a whole scan. */
static bool scan_to_end(Scan *sc, const Select *s, Expr *const *calls, const AggKind *kinds, int nagg, bool bare) {
    if (bare && s->having) return false; /* (SQLite reads all rows then) */
    if (bare && sc->sl->n == 1 && sc->sl->src[0].indexed_by) return false; /* (INDEXED BY, NOT INDEXED: by that order, whose first row shows) */
    if (!nagg || s->ngroup || (kinds[0] != AGG_MIN && kinds[0] != AGG_MAX) || sc->sl->n != 1 || sc->done || sc->failed) return false;
    const Expr *x = calls[0]->nargs == 1 ? calls[0]->args[0] : NULL;
    if (!x || (x->kind == EX_COLUMN && !x->depth && gives_value(s->where, x))) return false;
    Table *t = sc->sl->src[0].t;
    if (kinds[0] == AGG_MAX && (bare || x->coll) && x->kind == EX_COLUMN && !x->depth && goes_down(t, x->col)) return false;
    if (x->kind != EX_COLUMN || x->depth != 0 || x->coll) { /* (an index on the expression, or with the collation) */
        const bool shows = bare || x->coll; /* (equal texts differ: 'b' and 'B') */
        if (nagg > 1 || calls[0]->agg_filter || (t->rows.len < ROWS_FROM(64) && !shows)) return false;
        if (!scan_order_index(sc, s->where, &x, 1, shows)) return shows && as_walked(sc, x, kinds[0] == AGG_MAX);
        if (kinds[0] == AGG_MAX) scan_descend(sc, &x->col, x->kind == EX_COLUMN && !x->depth);
        return true;
    }
    for (int i = 0; i < nagg; i++) { /* (max(a), max(a) is one) */
        const Expr *y = calls[i]->nargs == 1 ? calls[i]->args[0] : NULL;
        if (kinds[i] != kinds[0] || calls[i]->agg_filter || !y || y->kind != EX_COLUMN || y->col != x->col || y->depth != 0) return false;
    }
    if (t->stream || t->gen || t->origin || (t->rows.len < ROWS_FROM(64) && !bare)) return false;
    const bool rowid = x->col == -1 || x->col == t->ipk;
    if (!sc->narrowed && s->where) { /* (an index that finds the rows, too) */
        sc->only_used = true;
        const bool found = scan_order_index(sc, s->where, &x, 1, bare);
        sc->only_used = false;
        if (found) {
            if (kinds[0] == AGG_MAX) scan_descend(sc, &x->col, x->kind == EX_COLUMN && !x->depth);
            return true;
        }
    }
    if (!sc->narrowed) {
        if (s->where && !bare) return false;
        if (!rowid) {
            if (bare && colidx_of(t, x->col)) colidx_build_now(t, x->col);
            if (!scan_index_order(sc, x->col)) return false;
        }
    }
    if (!scan_sorted_by(sc, &x->col, 1) && !(sc->ix_n > 16 && scan_order_index(sc, s->where, &x, 1, false))) return bare && as_walked(sc, x, kinds[0] == AGG_MAX);
    if (kinds[0] == AGG_MAX) scan_descend(sc, &x->col, x->kind == EX_COLUMN && !x->depth);
    return true;
}

/* w gives column g one value: in which direction it is sorted counts for nothing. */
static bool one_value(const Expr *w, const Expr *g) { return g->kind == EX_COLUMN && !g->depth && where_fixes(w, g->col); }

/* ORDER BY has the GROUP BY terms, in the other direction than the index
 * that the rows of the groups are read by (o): it is walked backwards. */
static bool walked_back(const Select *s, const ResultCol *rcs, const int *ref, const GroupOrder *o) {
    if (!o || s->norder != s->ngroup) return false;
    int turned = 0, last = -1;
    for (int j = 0; j < o->n; j++) {
        const int i = o->term[j];
        const Expr *g = s->group[i], *by = ref[i] >= 0 ? rcs[ref[i]].e : s->order[i].e;
        if (one_value(s->where, g)) continue;
        if (i < last) return false; /* (the index has them in another order: the groups are sorted once more) */
        last = i;
        turned++;
        if (!by || g->kind != EX_COLUMN || by->kind != EX_COLUMN || g->depth || by->depth || g->col != by->col || s->order[i].desc == o->desc[j]) return false;
    }
    return turned > 0;
}

/* The rows come sorted by the groups (o, or that backwards: turned), and the
 * groups are asked for in this order: the first ones are done first. */
static bool in_line(const Select *s, const ResultCol *rcs, const int *ref, const GroupOrder *o, bool turned) {
    if (!o || (s->norder ? s->norder != s->ngroup : o->odd)) return false;
    for (int j = 0, last = -1; j < o->n; j++) {
        const int i = o->term[j];
        if (one_value(s->where, s->group[i])) continue;
        if (i < last || (!s->norder && o->desc[j])) return false;
        last = i;
        if (!s->norder) continue;
        const Expr *by = ref[i] >= 0 ? rcs[ref[i]].e : s->order[i].e;
        if (!by || s->order[i].e->kind == EX_COLLATE || s->order[i].nulls || !expr_same(by, s->group[i]) || s->order[i].desc != (o->desc[j] != turned)) return false;
    }
    return true;
}

/* Can the order of the rows make the groups' order another one than that of
 * the GROUP BY terms, or make the directions of ORDER BY (norder terms, or a
 * window's) count for it? */
static bool order_shows(const Select *s, const Table *t, int norder) {
    if (s->ngroup > 1 || (s->ngroup && (norder == 1 || t->xindexes.len))) return true;
    for (size_t k = 0; s->ngroup && k < t->indexes.len; k++) {
        if (t->indexes.items[k].desc) return true;
    }
    for (size_t k = 0; s->ngroup && k < t->keys.len; k++) {
        if (t->keys.items[k].desc) return true;
    }
    return false;
}

/* GROUP BY a column that SQLite walks an index for (group_by_index): the
 * rows of a group then come in the index's order, or backwards for ORDER
 * BY that column DESC. Followed when it shows: a bare column or an
 * aggregate that depends on the order, over an index of several columns
 * or backwards. */
static void group_walk(Scan *sc, const Select *s, const ResultCol *rcs, const int *ref, const AggKind *kinds, int nagg,
                       bool bare, Arena *a) {
    if (s->ngroup != 1 || sc->sl->n != 1 || sc->done || sc->failed || sc->planned) return;
    for (int i = 0; i < nagg; i++) bare = bare || kinds[i] == AGG_GROUP_CONCAT;
    const Expr *g = s->group[0];
    Table *t = sc->sl->src[0].t;
    if (!bare || g->kind != EX_COLUMN || g->depth != 0 || g->coll || t->stream || t->gen || t->origin || !group_by_index(s, sc->sl, a)) return;
    bool back = false;
    if (s->norder == 1 && s->order[0].desc) {
        const Expr *o = ref[0] >= 0 ? rcs[ref[0]].e : s->order[0].e;
        back = o->kind == EX_COLUMN && o->depth == 0 && o->col == g->col && !one_value(s->where, g);
    }
    if (g->col == -1 || g->col == t->ipk || !colidx_of(t, g->col)) return;
    const TableKey *k = colidx_of(t, g->col);
    if (!k || (k->n < 2 && !back)) return;
    if (!sc->narrowed) {
        colidx_build_now(t, g->col);
        if (!scan_index_order(sc, g->col)) return;
    } else if (!sc->covering) {
        scan_by_key(sc, k); /* (SQLite leaves a one-sided range on another index alone) */
    } else if (!sc->ix_key || sc->ix_key[0] != g->col) {
        return;
    }
    if (back) scan_reverse(sc);
}

/* Whole numbers whatever the row (not made from reals). */
static bool whole(const Expr *e) {
    switch (e->kind) {
    case EX_LITERAL: return e->lit.type == VT_INT || e->lit.type == VT_NULL;
    case EX_COLUMN: return e->aff == AFF_INTEGER;
    case EX_BINARY: return (e->op == OP_ADD || e->op == OP_SUB || e->op == OP_MUL) && whole(e->a) && whole(e->b);
    default: return false;
    }
}

/* Does the aggregate have the same result in every order of the rows? (A
 * sum of reals is rounded as they come.) */
static bool in_any_order(const Expr *e, AggKind kind) {
    if (kind == AGG_COUNT || kind == AGG_COUNT_STAR || kind == AGG_MIN || kind == AGG_MAX) return true;
    return (kind == AGG_SUM || kind == AGG_AVG || kind == AGG_TOTAL) && e->nargs == 1 && whole(e->args[0]);
}

bool group_runs(const Scan *sc, const Select *s, bool in_order) {
    if (!s->ngroup || s->ngroup > sc->nrun) return false;
    for (int i = 0; i < s->ngroup; i++) {
        const Expr *g = s->group[i];
        if (g->kind != EX_COLUMN || g->depth || g->coll) return false;
        int j = 0;
        while (j < s->ngroup && sc->run_cols[j] != g->col) j++;
        if (j == s->ngroup || (in_order && j != i)) return false;
    }
    return s->ngroup < 2 || s->group[0]->col != s->group[1]->col;
}

/* GROUP BY plain columns, ordered by them (or not at all; down: as an index
 * with DESC has them then), with a LIMIT: the rows come in that order, so the
 * first groups are the answer (scan_first_keys). */
static bool groups_first(Scan *sc, const Select *s, const ResultCol *rcs, const int *ref, int64_t keep, bool down) {
    if (!s->ngroup || keep < 1 || s->norder > s->ngroup) return false;
    const bool desc = s->norder ? s->order[0].desc : down;
    if (desc && s->norder < s->ngroup && !down) return false; /* (ties would come backwards) */
    for (int i = 0; i < s->ngroup && desc; i++) {
        if (one_value(s->where, s->group[i])) return false; /* (as would the rows of the group: walked_back) */
    }
    for (int i = 0; i < s->norder; i++) {
        const Expr *o = ref[i] >= 0 ? rcs[ref[i]].e : s->order[i].e, *g = s->group[i];
        if (s->order[i].desc != desc || s->order[i].nulls || !expr_same(o, g) || o->coll != g->coll) return false;
    }
    if (sc->nrun) return !desc && group_runs(sc, s, true);
    return scan_first_keys(sc, (const Expr *const *)s->group, s->ngroup, desc, keep, s->where);
}

/* Did conditions narrow the scan of a table to rows that are still many? */
static bool many_left(const Scan *sc) {
    if (sc->sl->n != 1 || !sc->narrowed || sc->started || sc->failed) return false;
    const size_t all = sc->sl->src[0].t->rows.len, left = sc->ix ? sc->ix_n : sc->end > sc->next ? sc->end - sc->next : 0;
    return left > all / 16;
}

/* GROUP BY … ORDER BY min(distance) LIMIT k (or max(1 - distance) DESC,
 * score.c), and SELECT min(distance) FROM …: groups from the nearest rows
 * alone (jointopk.c). A group's nearest row is among them if any of its
 * rows is, so k groups are the answer if there are as many.
 *
 * Rows without a distance come first, but a group of theirs only does if all
 * of its rows are without: so these groups are looked at by themselves. If each
 * has a row with a distance, the rounds go on without the others. */
typedef struct Nearest {
    JoinTopk j;    /* the last round's */
    size_t take;   /* so many rows (0: as many as seems right) */
    size_t got;    /* so many groups came of the last round */
    bool again;    /* too few groups in them: take more */
    bool off;      /* not that kind of query, or no use */
    struct Star *star; /* … as a query on one table alone (star_near) */
    enum { NONES_IN, NONES_ALONE, NONES_OUT } nones;
    uint32_t *mates;   /* NONES_ALONE: the rows of those groups */
    size_t nmates;
    bool redo;         /* the same round, with nones changed */
} Nearest;

static bool nearest_scan(Nearest *near, Scan *sc, Select *s, const ResultCol *rcs, int ncols, const int *ref, const ExprList *wins, Expr *const *calls,
                         const AggKind *kinds, int nagg, int64_t most, bool *all) {
    JoinTopk j;
    if (!s->ngroup && !nagg) return false;
    const Expr *e = !s->ngroup ? calls[0] : ref[0] >= 0 ? rcs[ref[0]].e : s->order[0].e;
    OrderTerm by = s->ngroup ? s->order[0] : (OrderTerm){.e = (Expr *)e, .desc = kinds[0] == AGG_MAX, .nulls = 2};
    Score all_of, each;
    if (!score_of(sc->ctx, e, &all_of) || !all_of.agg || all_of.down != by.desc) return false;
    const Expr *arg = all_of.agg->args[0];
    if (!score_of(sc->ctx, arg, &each)) return false;
    for (int i = 0; i < nagg; i++) { /* (each takes the group's nearest row) */
        if (kinds[i] != (each.down ? AGG_MAX : AGG_MIN) || calls[i]->nargs != 1 || !same_score(sc, calls[i]->args[0], arg)) return false;
    }
    if (!join_topk_plan(&j, sc, score_per_row(sc->ctx->arena, e, all_of.agg), &by, most)) return false;
    j.exact = true;
    if (near->nones == NONES_ALONE) j.given = near->mates, j.ngiven = near->nmates;
    if (near->nones == NONES_OUT) j.order.nulls = 2;
    if (near->take) {
        j.take = near->take;
        j.needed = near->j.needed;
        j.join_ns = near->j.join_ns;
        j.among = near->j.among;
        if (sc->sl->n > 1 && !by.desc && (near->star = star_near(s, sc->sl, sc->ctx, rcs, ncols, ref, wins, &j, 0)) != NULL) return false;
    } else if (sc->sl->n > 1 && join_topk_first(&j, s, sc->sl, sc->ctx, most)) {
        return false;
    } else if (sc->sl->n > 1 && !by.desc && (near->star = star_near(s, sc->sl, sc->ctx, rcs, ncols, ref, wins, &j, 0)) != NULL) {
        return false;
    } else if (sc->sl->n == 1 && !s->ngroup) {
        j.take = j.score ? 9 : 1; /* (rows with the last score go: jointopk.c drop_last) */
    }
    near->j = j;
    near->take = j.take;
    /* (a row without a distance does not make its group the first one) */
    const bool ok = j.take <= j.rows / 8 && join_topk_round(&j, sc, s, all);
    if (ok && !*all && j.nones) {
        near->redo = near->nones == NONES_IN && s->ngroup && join_topk_mates(&j, sc, s, &near->mates, &near->nmates);
        near->nones = NONES_ALONE;
        return false;
    }
    if (ok && *all) join_topk_told(s, false);
    return ok;
}

/* SELECT q.id, c.id, min(vec_distance_cosine(c.v, q.v)) FROM q, c GROUP BY
 * q.id: a search per row of q finds the row of c that counts (nearest.c); also
 * max() of a score that falls with the distance. */
static struct Nearest *nearest_of_each(Select *s, const SourceList *sl, EvalCtx *ctx, const Expr *call, AggKind kind, int nagg) {
    Score of;
    if (sl->n != 2 || !s->ngroup || nagg != 1 || (kind != AGG_MIN && kind != AGG_MAX) || call->nargs != 1 || call->agg_filter || call->nagg_order) return NULL;
    if (!score_of(ctx, call->args[0], &of) || of.agg || of.down != (kind == AGG_MAX)) return NULL;
    for (int i = 0; i < of.n; i++) {
        if (of.step[i].op == OP_NONE) return NULL; /* (rounded: a farther row may count as much) */
    }
    OrderTerm *by = arena_alloc(ctx->arena, sizeof *by * (size_t)(s->ngroup + 1));
    for (int i = 0; i < s->ngroup; i++) by[i].e = s->group[i];
    by[s->ngroup] = (OrderTerm){.e = (Expr *)of.in, .nulls = 2}; /* (min() skips a distance that is NULL) */
    const Value *row = ctx->row; /* (the scan's that is there already) */
    struct Nearest *x = nearest_begin(s, sl, ctx, &(WinNeed){.each = 1, .by = by, .nby = s->ngroup + 1, .npart = s->ngroup});
    if (!x) ctx->row = row;
    return x;
}

static bool grouped(Select *s, const SourceList *sl, ResultCol *rcs, int ncols, int *ref, EvalCtx *ctx,
                    ExprList *wins, int64_t limit, int64_t offset, RowSink *sink, Nearest *near, GroupLead *lead);

/* Is a result column the min() or max() of a distance's score? */
static bool best_distance(const ResultCol *rcs, int ncols, EvalCtx *ctx) {
    for (int i = 0; i < ncols; i++) {
        const Expr *e = rcs[i].e;
        Score sc;
        while ((e->kind == EX_BINARY || e->kind == EX_UNARY) && e->a) e = e->a->konst && e->b ? e->b : e->a;
        if (e->kind != EX_FUNC || e->win || e->nargs != 1 || (aggregate_kind(e) != AGG_MIN && aggregate_kind(e) != AGG_MAX)) continue;
        if (e->args[0]->kind != EX_COLUMN && score_of(ctx, e->args[0], &sc)) return true;
    }
    return false;
}

bool grouped_near(Select *s, const SourceList *sl, ResultCol *rcs, int ncols, int *ref, EvalCtx *ctx,
                  ExprList *wins, int64_t limit, int64_t offset, RowSink *sink, bool *done) {
    Nearest near = {0};
    *done = false;
    near.off = (s->ngroup ? limit < 1 || limit >= INT64_MAX - offset || !s->norder : !limit || !best_distance(rcs, ncols, ctx)) || s->having ||
               s->distinct || wins->len || join_topk_skip(s);
    while (!near.off) {
        near.again = near.redo = false;
        const bool ok = grouped(s, sl, rcs, ncols, ref, ctx, wins, limit, offset, sink, &near, NULL);
        if (!ok || !near.again) return *done = true, ok;
        if (near.redo) continue;
        if (near.off || !join_topk_next(&near.j, s, s->ngroup ? limit + offset : 1, near.got)) break;
        near.take = near.j.take;
    }
    return true;
}

bool select_grouped(Select *s, const SourceList *sl, ResultCol *rcs, int ncols, int *ref, EvalCtx *ctx,
                    ExprList *wins, int64_t limit, int64_t offset, RowSink *sink) {
    bool done;
    const bool near = grouped_near(s, sl, rcs, ncols, ref, ctx, wins, limit, offset, sink, &done);
    if (done) return near;
    const bool some = (sl->n > 1 || (sl->n == 1 && sl->src[0].t->origin)) && s->ngroup && limit > 0 && limit < INT64_MAX - offset && !s->distinct && !wins->len;
    const bool few = s->having && s->ngroup && sl->n == 1 && limit > 0 && limit < INT64_MAX - offset && !s->distinct && !wins->len;
    GroupLead lead = {.take = some ? lead_take(limit + offset) : 0, .few = few ? lead_take(limit + offset) : 0};
    for (int round = 0;; round++) {
        const bool ok = grouped(s, sl, rcs, ncols, ref, ctx, wins, limit, offset, sink, NULL, &lead);
        if (!ok || !lead.again) return ok;
        const int64_t more = lead.few * 8 < 1000 ? lead.few * 8 : 0;
        if (sl->n == 1 && lead.part) lead = (GroupLead){.take = round < (s->having ? 1 : 2) ? lead.next : 0, .few = lead.few};
        else lead = (GroupLead){.take = sl->n > 1 ? lead.take * 4 : 0, .few = more};
    }
}

/* A join of two tables whose second one's rows are only counted (scan_counts): are the lookups
 * for the first one's rows sooner done than a pass over the copies of the second one's columns? */
static bool counted_soon(Scan *sc) {
    enum { LOOKUP_NS = 180, COPY_NS = 6 };
    const int o = sc->ord ? sc->ord[0] : 0;
    return sc->sl->n == 2 && own_share(sc, o) * (double)sc->sl->src[o].t->rows.len * LOOKUP_NS < (double)sc->sl->src[1 - o].t->rows.len * COPY_NS;
}

static bool grouped(Select *s, const SourceList *sl, ResultCol *rcs, int ncols, int *ref, EvalCtx *ctx,
                    ExprList *wins, int64_t limit, int64_t offset, RowSink *sink, Nearest *near, GroupLead *lead) {
    Arena *a = ctx->arena;
    ExprList calls = {0};
    if (!group_bind(s, sl, rcs, ncols, ref, ctx, &calls)) return false;
    Expr *on_keys, *on_all;
    having_split(ctx, s, &on_keys, &on_all);
    int nagg = (int)calls.len;
    AggKind *kinds = arena_alloc(a, sizeof(AggKind) * (size_t)(nagg + 1));
    for (int i = 0; i < nagg; i++) kinds[i] = aggregate_kind(calls.items[i]);

    int bare_agg = -1;
    for (int i = 0; i < nagg; i++) {
        if (kinds[i] == AGG_MIN || kinds[i] == AGG_MAX) bare_agg = i;
    }
    /* collations of the GROUP BY terms (texts equal under them group together) */
    int *gcoll = arena_alloc(a, sizeof(int) * (size_t)(s->ngroup + 1));
    bool any_coll = false;
    for (int i = 0; i < s->ngroup; i++) any_coll |= (gcoll[i] = expr_collation(s->group[i])) != 0;
    struct Star *alone = near ? NULL : star_alone(s, sl, ctx, rcs, ncols, ref, wins, &calls);
    if (alone) {
        vec_free(&calls);
        return select_grouped(alone->s, &alone->sl, alone->rcs, ncols, ref, &alone->ctx, &alone->wins, limit, offset, sink);
    }
    Scan sc;
    scan_init(&sc, sl, s->from, ctx);
    sc.can_stream = sc.can_cover = sc.can_count = !wins->len;
    sc.end_rows = !wins->len && !s->ngroup && sl->n == 1 && rowid_ends(calls.items, kinds, nagg, sl->src[0].t->ipk);
    const int64_t most = limit > INT64_MAX - offset ? INT64_MAX : limit + offset;
    bool near_all = false;
    if (near && !nearest_scan(near, &sc, s, rcs, ncols, ref, wins, calls.items, kinds, nagg, s->ngroup ? most : 1, &near_all)) {
        struct Star *star = near->star;
        near->again = !star;
        near->off = !star && !near->redo;
        vec_free(&calls);
        if (star) return select_grouped(star->s, &star->sl, star->rcs, ncols, ref, &star->ctx, &star->wins, limit, offset, sink);
        return !sc.failed;
    }
    const bool bare = reads_bare(s, rcs, ncols, ref);
    if (nagg == 1 && !wins->len && !s->ngroup && !(bare && s->having) && sl->n == 1 && (kinds[0] == AGG_MAX || kinds[0] == AGG_MIN)) {
        const Expr *x = calls.items[0]->args[0];
        const bool column = x->kind == EX_COLUMN && !x->depth && x->col >= 0;
        if (column || ix_has_item(ctx, sl->src[0].t, x)) {
            sc.first_rows = 1; /* (the rows with the greatest value, or the smallest that is one) */
            sc.last_rows = kinds[0] == AGG_MAX;
            sc.order_by = column ? x->col : ORDER_ITEM;
            sc.order_e = column ? NULL : x;
            sc.order_coll = expr_collation(x);
            sc.order_nulls = !sc.last_rows;
        }
    }
    sc.any_order = !wins->len && !bare && !any_coll;
    for (int i = 0; i < nagg; i++) sc.any_order = sc.any_order && in_any_order(calls.items[i], kinds[i]);
    bool counts_only = !near && !wins->len && !s->ngroup && !bare && nagg > 0;
    for (int i = 0; i < nagg; i++) counts_only = counts_only && kinds[i] == AGG_COUNT_STAR;
    const int64_t counted = counts_only ? cold_counted(&sc, s->where) : -1;
    Group end = {0};
    bool ended = false;
    const Expr *of = nagg == 1 && calls.items[0]->nargs == 1 ? calls.items[0]->args[0] : NULL;
    const bool shows = of && (bare || expr_collation(of) || expr_affinity_of(of) == AFF_NONE); /* (which of several equal values it is) */
    if (shows && !wins->len && !near && !end_row(s, sl, ctx, calls.items[0], kinds[0], bare, &end, &ended)) {
        vec_free(&calls);
        return false;
    }
    if (counted >= 0 || ended) sc.done = true;
    const GroupOrder *before = NULL; /* (indexes on expressions are not seen in a table whose rows pass by from the file) */
    if (sl->n == 1 && s->ngroup && !near && sl->src[0].t->origin && sl->src[0].t->xindexes.len) {
        Scan one;
        scan_init(&one, sl, s->from, ctx);
        before = access_row_order(&one, s->where).groups;
    }
    if (lead) lead_groups(lead, &sc, s, rcs, ncols, ref, most);
    struct JoinGroups *pre = NULL;
    const GroupOrder *loops = NULL; /* (sc.groups before pre) */
    if (!near && !(lead && lead->narrowed)) {
        sc.sorts = sc.resorts = sl->n > 1;
        if (sl->n > 1) star_in_file(&sc, s, rcs, ncols, ref, wins, &calls, kinds);
        scan_narrow(&sc, s->where);
        /* (rows of a smaller table with their partners' sums: a lookup for each of its rows, not of those) */
        if (sc.star_left && sl->n == 2 && !wins->len && table_rows(sl->src[1].t) > table_rows(sl->src[0].t) * 2) pre = join_groups_begin(&sc, s, calls.items, kinds, nagg, true);
        struct Star *star = sc.star_left && !pre ? star_of(&sc, sc.star_src - 1, 0, s, rcs, ncols, ref, wins) : NULL;
        if (star) {
            vec_free(&calls);
            return select_grouped(star->s, &star->sl, star->rcs, ncols, ref, &star->ctx, &star->wins, limit, offset, sink);
        }
        if (sc.star_left) {
            loops = sc.groups;
            if (!pre && !wins->len) pre = join_groups_begin(&sc, s, calls.items, kinds, nagg, false);
            if (!pre || !join_groups_parents(pre)) {
                scan_init(&sc, sl, s->from, ctx);
                sc.can_stream = sc.can_cover = !wins->len;
                sc.sorts = sc.resorts = !pre;
                scan_narrow(&sc, s->where);
            }
        }
    }
    const bool first = near || pre || (lead && lead->leads); /* only the first rows of a table lead (or a table stands for another): no other way to scan, and no order */
    /* (a column that is not BINARY: as long as the scan has no order yet) */
    const bool texts = nagg && calls.items[0]->nargs == 1 && calls.items[0]->args[0]->kind == EX_COLUMN && calls.items[0]->args[0]->coll;
    bool one_end = texts && !wins->len && !first && scan_to_end(&sc, s, calls.items, kinds, nagg, bare);
    if (!first && !one_end) scan_covering(&sc, s);
    one_end = one_end || (!wins->len && !first && scan_to_end(&sc, s, calls.items, kinds, nagg, bare));
    if (!first) group_walk(&sc, s, rcs, ref, kinds, nagg, bare, a);
    const GroupOrder *order = lead && lead->part && !s->norder ? NULL : pre ? loops : sc.groups; /* (the first groups by their keys) */
    if (s->of_star) order = s->star_groups;
    bool by_index = false; /* SQLite's rows come by an index, which shows */
    const WindowSpec *first_win = wins->len ? window_first(wins) : NULL;
    bool line = false;
    if (sl->n == 1 && !first && (any_coll || order_shows(s, sl->src[0].t, first_win ? first_win->npart + first_win->norder : s->norder))) {
        Scan one;
        scan_init(&one, sl, s->from, ctx);
        const RowOrder rows = access_row_order(&one, s->where);
        if (!s->of_star) order = before && sl->src[0].t->stream ? before : rows.groups;
        by_index = (rows.how == ROWS_BY_INDEX || rows.how == ROWS_BY_SIDES) && sl->src[0].t->rows.len < LARGE_TABLE_ROWS;
        const bool turned = sc.planned && !first_win && walked_back(s, rcs, ref, order);
        if (turned) scan_reverse(&sc);
        line = sc.by_plan && !s->of_star && in_line(s, rcs, ref, order, turned);
    }
    const int64_t wanted = !s->having ? most : lead ? lead->few : 0;
    bool ends = !first && !wins->len && !s->distinct && limit > 0 && most < INT64_MAX && wanted > 0;
    line = line && ends;
    const bool down = !s->norder && s->ngroup == 1 && order && order->n && order->desc[0] && sc.any_order;
    bool first_groups = line || (ends && (down || !(order && order->odd)) && groups_first(&sc, s, rcs, ref, wanted, down));
    ends = ends && !any_coll;
    if (ends && !first_groups && !by_index && (down || !(order && order->odd)) && many_left(&sc)) { /* WHERE found the rows in another order: by the groups' instead? */
        Scan by;
        scan_init(&by, sl, s->from, ctx);
        first_groups = groups_first(&by, s, rcs, ref, wanted, down);
        if (first_groups) sc = by;
    }
    const bool counts = !wins->len && !first && scan_counts(&sc, s, rcs, ncols, ref, calls.items, kinds, nagg);
    const int all = sl->n == 1 ? sl->src[0].t->ncols : sl->width;
    GroupScan gs = {.sc = &sc, .s = s, .calls = calls.items, .kinds = kinds, .nagg = nagg, .read = wins->len ? all : reads_upto(s, rcs, ncols, ref, all), .bare_agg = bare_agg, .coll = any_coll ? gcoll : NULL,
                    .copies = !one_end && !first_groups && !first, .counts = counts, .one_end = one_end, .first = first_groups ? wanted : 0, .runs = group_runs(&sc, s, false)};
    gs.pre = pre;
    if (!first && !first_groups && sl->n > 1 && !(counts && counted_soon(&sc))) {
        struct Star *star = near || s->no_join_groups ? NULL : star_begin(&sc, s, rcs, ncols, ref, wins);
        if (star) {
            vec_free(&calls);
            return select_grouped(star->s, &star->sl, star->rcs, ncols, ref, &star->ctx, &star->wins, limit, offset, sink);
        }
        gs.pre = pre = wins->len ? NULL : join_groups_begin(&sc, s, calls.items, kinds, nagg, counts);
        if (pre && !join_groups_parents(pre)) {
            scan_init(&sc, sl, s->from, ctx);
            scan_narrow(&sc, s->where);
        }
    }
    if (nagg && !first && !first_groups && !counts && !pre) gs.near = nearest_of_each(s, sl, ctx, calls.items[0], kinds[0], nagg);
    if (gs.near) gs.copies = false;
    bool part = first_groups;
    if (ends && s->ngroup && !first_groups && !one_end && sl->n == 1) {
        const bool as = order && order->n; /* (without ORDER BY: as they come) */
        const OrderTerm up = {.e = s->group[as ? order->term[0] : 0], .desc = as && order->desc[0]}, *by = s->norder ? &s->order[0] : &up;
        const Expr *e = s->norder && ref[0] >= 0 ? rcs[ref[0]].e : by->e;
        bool key = false;
        for (int i = 0; i < s->ngroup; i++) key = key || expr_same(e, s->group[i]);
        part = key && scan_top_keys(&sc, s->where, e, by, wanted, TOP_VALUES);
    }
    if (!first && !first_groups && !pre && !gs.near) join_walk_by_key(&sc);
    bool ok = !sc.failed && group_rows(&gs);
    nearest_end(gs.near);
    if (pre && !gs.borrowed) join_groups_end(pre);
    if (gs.lost) { /* (from the rows themselves) */
        cold_unfill(&sc);
        groups_free(&gs);
        vec_free(&calls);
        s->no_join_groups = true;
        return grouped(s, sl, rcs, ncols, ref, ctx, wins, limit, offset, sink, near, lead);
    }
    const bool lone = near && ok && near->nones == NONES_ALONE;
    for (size_t g = 0; g < gs.groups.len && lone && !near->off; g++) {
        Value v;
        near->off = !agg_final(&gs.groups.items[g].states[0], kinds[0], calls.items[0], ctx, &v) || v.type == VT_NULL;
    }
    if (lone) near->nones = NONES_OUT, near->redo = !near->off;
    if (lone || (near && ok && !near_all && (int64_t)gs.groups.len < (s->ngroup ? most : 1))) {
        near->got = gs.groups.len;
        cold_unfill(&sc);
        groups_free(&gs);
        vec_free(&calls);
        near->again = true;
        return true;
    }
    if (s->ngroup && !first_groups) plan_note(ctx->db, "USE HASH TABLE FOR GROUP BY, GROUPS SORTED BY KEY");
    const bool best = s->norder && limit >= 0 && most < INT64_MAX && !s->distinct && !wins->len;
    if (ok && s->ngroup && groups_cut(&gs, on_keys, on_all, !best ? NULL : ref[0] >= 0 ? rcs[ref[0]].e : s->order[0].e, s->order, most)) on_keys = on_all = NULL;
    if (ok && s->ngroup && gs.groups.len > 1 && !(s->any_order && !s->limit && !s->norder && !wins->len)) {
        sort_groups(&gs, order, first_win);
    }
    if (ok && s->ngroup == 0 && gs.groups.len == 0 && !((Db *)ctx->db)->dry) {
        Group ng = {.states = arena_alloc(a, sizeof(AggState) * (size_t)(nagg + 1))};
        for (int i = 0; i < nagg && counted >= 0; i++) ng.states[i].count = counted;
        int width = sl->n == 1 ? sl->src[0].t->ncols : sl->width;
        if (sl->n) ng.row = arena_alloc(a, sizeof(Value) * (size_t)(width + 1)); /* all NULL */
        if (ended) ng = end;
        else ctx->no_row = true;
        vec_push(&gs.groups, ng);
    }
    Collector c;
    collector_init(&c, s, rcs, ncols, ref, ctx, limit, offset);
    WinRows wrows = {0};
    Value *agg_vals = arena_alloc(a, sizeof(Value) * (size_t)(nagg + 1));
    for (size_t g = 0; g < gs.groups.len && ok; g++) {
        Group *gr = &gs.groups.items[g];
        if (g + 8 < gs.groups.len) __builtin_prefetch(gs.groups.items[g + 8].states);
        if (g + 4 < gs.groups.len) __builtin_prefetch(gs.groups.items[g + 4].row);
        ctx->row = gr->row;
        ctx->rowid = gr->rowid;
        bool keep;
        ok = where_ok(ctx, on_keys, &keep);
        if (!ok || !keep) continue;
        for (int i = 0; i < nagg && ok; i++) ok = agg_final(&gr->states[i], kinds[i], calls.items[i], ctx, &agg_vals[i]);
        if (!ok) break;
        ctx->agg_vals = agg_vals;
        ok = where_ok(ctx, on_all, &keep);
        if (ok && keep && wins->len) {
            Value *copy = arena_alloc_raw(a, sizeof(Value) * (size_t)(nagg + 1));
            memcpy(copy, agg_vals, sizeof(Value) * (size_t)nagg);
            vec_push(&wrows, ((WinRow){gr->row, gr->rowid, copy}));
        } else if (ok && keep) {
            ok = collect_row(&c);
        }
        ctx->agg_vals = NULL;
    }
    if (lead) lead->again = ok && (lead->part || (part && s->having)) && (int64_t)c.rows.len < most;
    if (lead && lead->part) {
        const double rows = (double)sl->src[0].t->rows.len, got = c.rows.len ? (double)c.rows.len : (double)most;
        lead->next = (int64_t)(rows * 1.25 * (double)most / got) + lead->take * (c.rows.len ? 1 : 4);
    }
    const bool done = ok && !(lead && lead->again);
    if (done && wins->len) ok = window_finish(s, rcs, ncols, ref, ctx, wins, wrows.items, wrows.len, limit, offset, sink);
    else if (done) ok = collector_finish(&c, limit, offset, sink);
    ctx->no_row = false;
    collector_free(&c);
    vec_free(&wrows);
    groups_free(&gs);
    if (gs.borrowed) join_groups_end(pre);
    vec_free(&calls);
    if (lead && lead->again) cold_unfill(&sc);
    return ok;
}
