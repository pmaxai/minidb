/* Whether a scan gives its rows in ORDER BY, GROUP BY or DISTINCT order, and
 * making it walk an index that does (select_int.h). */
#include "cold.h"
#include "colindex.h"
#include "select_int.h"

#include <string.h>

/* Some ORDER BY term is DESC. */
bool any_desc(const Select *s) {
    for (int i = 0; i < s->norder; i++) {
        if (s->order[i].desc) return true;
    }
    return false;
}

bool where_fixes(const Expr *w, int col) {
    if (!w) return false;
    if (w->kind == EX_BINARY && w->op == OP_AND) return where_fixes(w->a, col) || where_fixes(w->b, col);
    if (w->kind == EX_IN) { /* (a list of one constant is an equality to SQLite, too) */
        return !w->sub && !w->negated && w->nargs == 1 && !w->coll && w->a->kind == EX_COLUMN && w->a->depth == 0 && w->a->col == col && reads_no_row(NULL, w->args[0]);
    }
    if (w->kind != EX_BINARY || (w->op != OP_EQ && w->op != OP_IS)) return false;
    const Expr *a = w->a, *b = w->b;
    if (w->op == OP_IS && (a->truefalse || b->truefalse)) return false; /* (IS TRUE: every number but 0) */
    if (w->coll && !(w->op == OP_IS && b->kind == EX_LITERAL && b->lit.type == VT_NULL)) return false; /* (NOCASE: 'a' and 'A' pass) */
    /* (a number of a column or CAST finds the texts '2' and '2.0') */
    return (a->kind == EX_COLUMN && a->depth == 0 && a->col == col && reads_no_row(NULL, b) && !access_conv_col(a->aff, b)) ||
           (b->kind == EX_COLUMN && b->depth == 0 && b->col == col && reads_no_row(NULL, a) && !access_conv_col(b->aff, a));
}

/* The rows of t pass through from the file in rowid order (cold_stream.c), unless they come from an index. */
static bool stream_sorted(const Select *s, const ResultCol *rcs, const int *ref, const Table *t) {
    for (int i = 0; i < s->norder; i++) {
        const Expr *e = ref[i] >= 0 ? rcs[ref[i]].e : s->order[i].e;
        if (!e || e->kind != EX_COLUMN || e->depth || e->coll) return false;
        if (where_fixes(s->where, e->col)) continue;
        return (e->col == -1 || e->col == t->ipk) && !s->order[i].desc && s->order[i].nulls != 2 && cold_stream_by_rowid(t);
    }
    return true;
}

/* Whether a one-table scan yields its rows in ORDER BY order (terms on
 * columns WHERE fixes left out): ascending terms (NULLs first) on plain
 * columns that match the scan's index order (index columns, then rowid)
 * or rowid order; or DESC terms only, the scan then running backwards
 * (Scan.reverse), so ties come last rowid first, as from SQLite walking
 * an index backwards (with NULLS FIRST the reversed rows are still sorted:
 * false). An unnarrowed scan is switched to the order of an index on the
 * first term when that makes it presorted. Ties then arrive in the order
 * the collector keeps them. */
bool presorted_scan(const Select *s, const SourceList *sl, const ResultCol *rcs, const int *ref, Scan *sc,
                           EvalCtx *ctx) {
    enum { NO_COLUMN = -2 };
    if (s->distinct || s->norder == 0 || sl->n != 1) return false;
    if (sl->src[0].t->stream) return stream_sorted(s, rcs, ref, sl->src[0].t);
    int *cols = arena_alloc(ctx->arena, sizeof(int) * (size_t)s->norder);
    const Expr **by = arena_alloc(ctx->arena, sizeof *by * (size_t)s->norder);
    int n = 0, ndesc = 0, nfirst = 0;
    bool plain = true, columns = true;
    Table *t = sl->src[0].t;
    for (int i = 0; i < s->norder; i++) {
        const Expr *e = ref[i] >= 0 ? rcs[ref[i]].e : s->order[i].e;
        if (!e) return false;
        const bool col = e->kind == EX_COLUMN && e->depth == 0 && !e->coll;
        columns = columns && e->kind == EX_COLUMN;
        plain = plain && col; /* (else only an index on the expression, or with the collation, has the order) */
        if (col && where_fixes(s->where, e->col)) continue;
        if (s->order[i].desc) {
            ndesc++;
            nfirst += s->order[i].nulls == 1;
        } else if (s->order[i].nulls == 2) {
            return false;
        }
        by[n] = e;
        cols[n++] = col ? e->col : NO_COLUMN;
    }
    if (n == 0) return true; /* every term fixed: any order is sorted */
    if (ndesc && ndesc != n) return false;
    if (!ndesc && sc->reverse) return false; /* (SQLite goes through them backwards: ORDER BY b DESC, id, where b is fixed) */
    sc->one_value = false;
    /* (a DESC walk needs the index now: its tie order is SQLite's) */
    if (!(plain && (sc->narrowed || !sc->only_used) && scan_sorted_by(sc, cols, n))) {
        const bool rowid = by[0]->kind == EX_COLUMN && (cols[0] == -1 || cols[0] == t->ipk) && plain;
        if (!sc->narrowed && (rowid || (sc->by_rowids && columns))) return false; /* (or: equal rows by an index would come in another order) */
        if (!scan_order_index(sc, s->where, by, n, ndesc)) return false;
    }
    if (!sc->one_value && scan_desc_walk(sc, n, ndesc)) return nfirst == 0;
    if (ndesc && !sc->one_value) scan_descend(sc, cols, n);
    return nfirst == 0;
}

/* … by an index that also finds its rows by conditions of WHERE: better
 * than the first rows of a scan by column copies (scan_col_topk). */
bool presorted_index(const Select *s, const SourceList *sl, const ResultCol *rcs, const int *ref, Scan *sc, EvalCtx *ctx) {
    if (!s->where || sl->n != 1 || (sc->narrowed && !sc->picked)) return false;
    sc->only_used = true;
    const bool ok = presorted_scan(s, sl, rcs, ref, sc, ctx);
    sc->only_used = false;
    return ok;
}

/* Do the first rows of the index order the scan is in (a 32nd of all) hold
 * one more than so many different keys (columns c, or cols if that is no column) in rows that pass w? */
static bool keys_soon(const Scan *sc, const Table *t, const Expr *w, const Expr *const *cols, const int *c, int n, bool desc, int64_t keys) {
    EvalCtx *ctx = sc->ctx;
    const EvalCtx was = *ctx;
    DbError scratch = {0};
    ctx->err = &scratch;
    const Row *last = NULL;
    int64_t found = 0;
    const size_t part = sc->ix_n / 32;
    Value *had = arena_alloc(ctx->arena, sizeof *had * (size_t)n);
    for (size_t i = 0; i < part && found <= keys; i++) {
        const Row *r = t->rows.items[sc->ix[desc ? sc->ix_n - 1 - i : i]];
        Value v;
        ctx->row = r->vals;
        ctx->rowid = r->rowid;
        if (w && !eval_expr(ctx, w, &v)) break;
        if (w && value_truth(v) != 1) continue;
        bool same = last, ok = true;
        for (int k = 0; ok && k < n; k++) {
            if (cols[k]->kind != EX_COLUMN) {
                ok = eval_expr(ctx, cols[k], &v);
                same = ok && same && value_compare_coll(v, had[k], expr_collation(cols[k])) == 0;
                had[k] = v;
            } else {
                same = same && c[k] >= 0 && value_compare_coll(r->vals[c[k]], last->vals[c[k]], cols[k]->coll) == 0;
            }
        }
        if (!ok) break;
        found += !same;
        last = r;
    }
    *ctx = was;
    return found > keys;
}

bool scan_first_keys(Scan *sc, const Expr *const *cols, int n, bool desc, int64_t keys, const Expr *where) {
    if (sc->sl->n != 1 || n < 1 || keys < 1 || sc->done || sc->failed || sc->covering || sc->reverse) return false;
    Table *t = sc->sl->src[0].t;
    if (t->stream || t->gen || t->origin || t->rows.len < ROWS_FROM(1024)) return false;
    int *c = arena_alloc(sc->ctx->arena, sizeof(int) * (size_t)n);
    bool plain = true, columns = true;
    for (int i = 0; i < n; i++) {
        const Expr *e = cols[i];
        columns = columns && e->kind == EX_COLUMN;
        if (e->kind == EX_COLUMN ? e->depth != 0 : !ix_has_item(sc->ctx, t, e)) return false;
        plain = plain && e->kind == EX_COLUMN && !e->coll;
        c[i] = e->col;
    }
    if (!plain) { /* (an index with these collations, or on expressions) */
        const Scan was = *sc;
        if (!sc->narrowed && scan_order_index(sc, where, cols, n, columns) && !sc->one_value && sc->ix && keys_soon(sc, t, where, cols, c, n, desc, keys)) {
            if (desc) scan_reverse(sc);
            return true;
        }
        *sc = was;
        return false;
    }
    if (sc->narrowed || c[0] < 0 || c[0] == t->ipk) {
        if (!scan_sorted_by(sc, c, n)) return false;
    } else {
        if (!scan_index_order(sc, c[0])) return false;
        if (!scan_sorted_by(sc, c, n) || (where ? !keys_soon(sc, t, where, cols, c, n, desc, keys)
                                                : colidx_first_keys(t, c[0], desc, (size_t)keys, t->rows.len / 16) == SIZE_MAX)) {
            sc->ix = NULL; /* back to a plain scan */
            sc->ix_n = 0;
            sc->ix_key = NULL;
            sc->narrowed = false;
            sc->order_col = -1;
            return false;
        }
    }
    if (desc) scan_descend(sc, c, n);
    return true;
}

/* SELECT DISTINCT of plain columns that ORDER BY names all of, in one
 * direction, with a LIMIT: the rows come in that order, so the first
 * different ones are the answer (scan_first_keys). */
bool distinct_first(const Select *s, const ResultCol *rcs, int ncols, const int *ref, Scan *sc, int64_t keep) {
    if (!s->distinct || !s->norder) return false;
    const Expr **cols = arena_alloc(sc->ctx->arena, sizeof *cols * (size_t)s->norder);
    const bool desc = s->order[0].desc;
    for (int i = 0; i < s->norder; i++) {
        if (s->order[i].desc != desc || s->order[i].nulls) return false;
        cols[i] = ref[i] >= 0 ? rcs[ref[i]].e : s->order[i].e;
    }
    for (int k = 0; k < ncols; k++) {
        bool named = false;
        for (int i = 0; i < s->norder; i++) named = named || ref[i] == k || (rcs[k].e->kind == EX_COLUMN && cols[i]->kind == EX_COLUMN && cols[i]->col == rcs[k].e->col && !cols[i]->depth && !rcs[k].e->depth);
        if (!named) return false;
    }
    return scan_first_keys(sc, cols, s->norder, desc, keep, s->where);
}

/* Do the first rows of the index order on col that the scan is in (a 32nd
 * of all) hold keep rows that pass w (NULL: all do, a 16th), and their equals? */
static bool rows_soon(const Scan *sc, const Table *t, const Expr *w, int col, bool desc, int64_t keep) {
    EvalCtx *ctx = sc->ctx;
    const EvalCtx was = *ctx;
    DbError scratch = {0};
    ctx->err = &scratch;
    int64_t found = 0;
    const Row *last = NULL;
    bool soon = false;
    const size_t part = sc->ix_n / (w ? 32 : 16);
    for (size_t i = 0; i < part && !soon; i++) {
        const Row *r = t->rows.items[sc->ix[desc ? sc->ix_n - 1 - i : i]];
        if (found >= keep) {
            soon = value_compare(r->vals[col], last->vals[col]) != 0;
            continue;
        }
        Value v = v_int(1);
        ctx->row = r->vals;
        ctx->rowid = r->rowid;
        if (w && !eval_expr(ctx, w, &v)) break;
        if (value_truth(v) != 1) continue;
        found++;
        last = r;
    }
    *ctx = was;
    return soon;
}

/* How many of the first ORDER BY terms the scan's rows come sorted by, when
 * not by all of them (presorted_scan): ORDER BY day, id over an index on
 * day (0: none). With a LIMIT the scan can end once the first term has
 * gone past the rows kept. An unnarrowed scan is switched to an index on
 * the first term when its first rows are few enough. Joins: when the first
 * term is the outermost table's rowid, and further ones are those of the next
 * loops (no other term: *all). */
int sorted_prefix(const Select *s, const SourceList *sl, const ResultCol *rcs, const int *ref, Scan *sc,
                         const EvalCtx *ctx, int64_t keep, bool *all) {
    *all = false;
    if (s->distinct || !s->norder || !sl->n) return 0;
    const bool desc = s->order[0].desc;
    int *cols = arena_alloc(ctx->arena, sizeof(int) * (size_t)s->norder), n = 0, m = 0;
    if (sl->n > 1) {
        const Expr *e = ref[0] >= 0 ? rcs[ref[0]].e : s->order[0].e;
        if (s->order[0].nulls && (s->order[0].nulls == 1) == desc) return 0; /* (no index has the NULLs at that end) */
        if (e->kind != EX_COLUMN || e->depth != 0 || !scan_join_by(sc, e, desc, keep)) return 0;
        /* (ORDER BY a.id, b.id, … as the loops go through them) */
        const int outer = sc->ord ? sc->ord[0] : 0, c = access_level_col(sl, outer, e);
        const bool rowid = !desc && (c == sl->src[outer].t->ncols || c == sl->src[outer].t->ipk);
        for (m = 1; rowid && m < s->norder && m < sl->n; m++) {
            const Expr *x = ref[m] >= 0 ? rcs[ref[m]].e : s->order[m].e;
            const int k = sc->ord ? sc->ord[m] : m, at = x && x->kind == EX_COLUMN && !x->depth ? access_level_col(sl, k, x) : -1;
            if (at < 0 || (at != sl->src[k].t->ncols && at != sl->src[k].t->ipk) || s->order[m].desc || s->order[m].nulls || !access_level_by_rowid(sc, k)) break;
        }
        if (!rowid) m = 1;
        *all = s->norder == m;
        return m;
    }
    Table *t = sl->src[0].t;
    if (t->stream || t->gen || (sc->reverse && !desc)) return 0;
    for (; m < s->norder; m++) {
        const Expr *e = ref[m] >= 0 ? rcs[ref[m]].e : s->order[m].e;
        if (!e || e->kind != EX_COLUMN || e->depth != 0 || e->coll || s->order[m].desc != desc || s->order[m].nulls) break;
        if (where_fixes(s->where, e->col)) continue;
        cols[n++] = e->col;
        if (!m && !sc->narrowed && !(sc->by_rowids && sl->n == 1) && scan_index_order(sc, e->col)) {
            /* (rows are read in the index's order, all over memory: worth it for a small part) */
            if (e->col < 0 || !rows_soon(sc, t, s->where, e->col, desc, keep)) {
                sc->ix = NULL; /* back to a plain scan */
                sc->ix_n = 0;
                sc->ix_key = NULL;
                sc->narrowed = false;
                sc->order_col = -1;
                return 0;
            }
        }
        if (!scan_sorted_by(sc, cols, n)) {
            n--;
            break;
        }
    }
    if (!n) return 0; /* (nothing, or only terms WHERE fixes) */
    if (desc) scan_descend(sc, cols, n);
    return m;
}
