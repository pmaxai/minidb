/* min(x) or max(x) with other columns beside it, SELECT max(price), name FROM
 * products: SQLite plans that as the same query with ORDER BY x (max: DESC;
 * min: with the NULLs last) and stops at its first row, whose columns are the
 * others' values. Where several rows have the greatest value, that decides which
 * one it is; so for tables whose order counts the row is asked for that way.
 * (select_int.h end_row) */
#include "groupbest.h"
#include "keyidx.h"
#include "rowhold.h"
#include "select_int.h"

#include <string.h>

static bool nothing(RowSink *k, int ncols, const char *const *names) {
    (void)k, (void)ncols, (void)names;
    return true;
}

static bool plain_table(const Source *s) {
    const Table *t = s->t;
    return !t->stream && !t->gen && !t->fts && !t->origin && !t->partial && !t->unsorted && !s->lateral && !s->using_k && t->rows.len < LARGE_TABLE_ROWS;
}

/* Is there one way only to go through the table, or one that ours goes, too (bare: with other columns beside x)? */
static bool one_way(const SourceList *sl, const Select *s, const Expr *x, bool bare) {
    const Table *t = sl->src[0].t;
    if (sl->n > 1) return false;
    int n = 0;
    if (t->xindexes.len) return false;
    if (x->kind != EX_COLUMN || x->depth) return !s->where;
    for (size_t i = 0; i < t->indexes.len + t->keys.len; i++) {
        const TableKey *k = i < t->indexes.len ? &t->indexes.items[i] : &t->keys.items[i - t->indexes.len];
        int j = 0;
        while (j < k->n && k->cols[j] != x->col) j++;
        if (j == k->n) continue;
        if (s->where || k->desc || !bare || k->n > 1 || key_coll(t, k, 0)) return false;
        n += !j;
    }
    return n < 2 && (!n || !t->norowid);
}

static bool may_be_null(const SourceList *sl, const Expr *x) {
    for (int k = 0; k < sl->n && x->kind == EX_COLUMN && !x->depth; k++) {
        const int c = access_level_col(sl, k, x);
        if (c < 0) continue;
        return !(c == sl->src[k].t->ncols || sl->src[k].t->cols[c].not_null);
    }
    return true;
}

bool end_row(const Select *s, const SourceList *sl, EvalCtx *ctx, const Expr *call, AggKind kind, bool bare, Group *out, bool *found) {
    *found = false;
    const Db *db = ctx->db;
    if (!sl->n || s->ngroup || s->having || s->correlated || s->outer_aggs || s->of_star || !db || db->plan || db->dry || db->changing || (kind != AGG_MIN && kind != AGG_MAX) || call->nargs != 1 || call->args[0]->agg_filter) return true;
    double rows = 1; /* (a LIMIT would make other plans; where the join may have very many rows, it is given all the same) */
    for (int i = 0; i < sl->n; i++) {
        if (!plain_table(&sl->src[i])) return true;
        rows *= (double)sl->src[i].t->rows.len + 1;
    }
    const Expr *x = call->args[0];
    if (one_way(sl, s, x, bare)) return true;
    enum { ALL_ROWS = 1000000, MOST_NULLS = 500000 };
    Arena *a = ctx->arena;
    const int n = sl->n;
    Select *q = best_copy(a, s, s->where);
    ResultCol *rc = arena_alloc(a, sizeof *rc * (size_t)(n + 1));
    for (int i = 0; i < n; i++) {
        Expr *id = arena_alloc(a, sizeof *id);
        *id = (Expr){.kind = EX_COLUMN, .name = "rowid", .col = n > 1 ? sl->src[i].base + sl->src[i].t->ncols : -1, .aff = AFF_INTEGER, .bound = true};
        rc[i] = (ResultCol){id, NULL, "id"};
    }
    rc[n] = (ResultCol){(Expr *)x, NULL, "x"};
    q->cols = rc;
    q->ncols = n + 1;
    q->distinct = false;
    q->limit = q->offset = NULL;
    q->norder = 1;
    q->order = arena_alloc(a, sizeof *q->order);
    q->order[0] = (OrderTerm){.e = (Expr *)x, .desc = kind == AGG_MAX, .nulls = kind == AGG_MIN && may_be_null(sl, x) ? 2 : 0};
    q->of_end = true;
    int ref = n;
    ReadySelect r = {.of = q, .sl = (SourceList *)sl, .rcs = rc, .ncols = n + 1, .ref = &ref};
    EvalCtx own = *ctx;
    own.sel = q;
    RowSink none = {.err = ctx->err};
    RowHold h;
    row_hold(&h, &none, a, n + 1);
    h.sink.begin = nothing;
    bool ok = ready_rows(q, &r, &own, n > 1 && rows < ALL_ROWS ? -1 : 1, 0, &h.sink);
    const bool many = n > 1 && rows >= ALL_ROWS;
    if (ok && (n == 1 || many) && h.rows.len && h.rows.items[0][n].type == VT_NULL && !q->walked) { /* (then all of them) */
        row_hold_free(&h);
        row_hold(&h, &none, a, n + 1);
        h.sink.begin = nothing;
        ok = ready_rows(q, &r, &own, many ? MOST_NULLS : -1, 0, &h.sink);
    }
    const bool more = many && h.rows.len == MOST_NULLS;
    if (ok && h.rows.len && !more) { /* (without any value: the last row, unless an index is walked) */
        Value *row = arena_alloc(a, sizeof *row * (size_t)(sl->width + 1));
        const bool first = h.rows.items[0][n].type != VT_NULL || q->walked;
        const Value *id = h.rows.items[first ? 0 : h.rows.len - 1];
        bool all = true;
        for (int i = 0; i < n && all; i++) {
            const Table *t = sl->src[i].t;
            Value *at = row + sl->src[i].base;
            const long pos = id[i].type == VT_INT ? rowid_position(t, id[i].u.i) : -1;
            all = pos >= 0 || id[i].type == VT_NULL; /* (an outer join's row of NULLs) */
            if (pos < 0) continue;
            memcpy(at, t->rows.items[pos]->vals, sizeof *at * (size_t)t->ncols);
            at[t->ncols] = id[i];
        }
        *found = all;
        *out = (Group){.row = row, .rowid = n == 1 && all ? id[0].u.i : 0, .states = arena_alloc(a, sizeof(AggState))};
        own = *ctx;
        own.row = row;
        own.rowid = out->rowid;
        if (all) ok = agg_step(out->states, kind, call, &own);
    }
    row_hold_free(&h);
    return ok;
}
