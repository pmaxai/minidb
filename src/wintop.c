/* Window functions that need only some of the rows (select_int.h):
 *
 * - the first k by the window's own order: row_number() OVER (ORDER BY
 *   distance) … LIMIT 20, a running total's first page, or … WHERE rn <= 20
 *   around it (push.c sets Select.rn_most). They are found as by ORDER BY …
 *   LIMIT k (select_first_rows), so an index, a vector index, the column
 *   copies or the postings serve it.
 * - the first k of each partition: row_number() OVER (PARTITION BY customer
 *   ORDER BY day DESC) AS rn … WHERE rn <= 1. One pass over the rows keeps
 *   the best k per partition.
 *
 * Both only if every window function of the query shares one window and
 * looks at no later row. The rows left are numbered as all of them would
 * be (window_finish). */
#include "aggregate.h"
#include "functions.h"
#include "select_int.h"

#include <string.h>

enum { FIRST_MOST = 100000, EACH_MOST = 1000 };

/* Bound expressions that give the same value for every row. */
static bool same_value(const Expr *x, const Expr *y) {
    if (x == y) return true;
    if (!x || !y || x->kind != y->kind || x->op != y->op || x->negated != y->negated || x->glob != y->glob || x->cast_aff != y->cast_aff ||
        x->coll != y->coll || x->nargs != y->nargs || x->sub || y->sub || x->win || y->win || x->agg || y->agg || x->rown || y->rown) {
        return false;
    }
    switch (x->kind) {
    case EX_COLUMN: return x->depth == y->depth && x->col == y->col;
    case EX_LITERAL: return x->lit.type == y->lit.type && value_compare(x->lit, y->lit) == 0;
    case EX_FUNC:
        if (!x->fdef || x->fdef != y->fdef || x->fdef->nondet) return false;
        break;
    case EX_FTS_AUX:
        if (x->fts_fn != y->fts_fn || x->fts_slot != y->fts_slot || x->col != y->col) return false;
        break;
    case EX_UNARY: case EX_BINARY: case EX_BETWEEN: case EX_LIKE: case EX_CASE: case EX_CAST: case EX_COLLATE: break;
    default: return false;
    }
    if (!same_value(x->a, y->a) || !same_value(x->b, y->b) || !same_value(x->c, y->c)) return false;
    for (int i = 0; i < x->nargs; i++) {
        if (!same_value(x->args[i], y->args[i])) return false;
    }
    return true;
}

static bool nulls_first(const OrderTerm *o) { return o->nulls ? o->nulls == 1 : !o->desc; }

static bool same_term(const OrderTerm *x, const OrderTerm *y) {
    return x->desc == y->desc && nulls_first(x) == nulls_first(y) && same_value(x->e, y->e);
}

/* No two rows are equal in these terms: one is the table's rowid. */
static bool unique_order(const SourceList *sl, const OrderTerm *t, int n) {
    for (int i = 0; sl->n == 1 && i < n; i++) {
        const Expr *e = t[i].e;
        if (e->kind == EX_COLUMN && e->depth == 0 && (e->col == -1 || e->col == sl->src[0].t->ipk)) return true;
    }
    return false;
}

/* Its value depends on no row after the current one (unique: rows have no
 * peers, which count as the current one). */
static bool looks_back(const Expr *call, bool unique) {
    const WindowSpec *w = call->win;
    switch (window_kind(call)) {
    case WK_ROW_NUMBER: case WK_RANK: case WK_DENSE_RANK: return true;
    case WK_LAG: return call->nargs == 1 || (call->args[1]->kind == EX_LITERAL && call->args[1]->lit.type == VT_INT && call->args[1]->lit.u.i >= 0);
    case WK_AGG: case WK_FIRST_VALUE: case WK_LAST_VALUE: case WK_NTH_VALUE: break;
    default: return false;
    }
    if (w->exclude) return false;
    if (w->frame == FR_NONE) return unique;
    return w->fstart <= FB_CURRENT && (w->fend < FB_CURRENT || (w->fend == FB_CURRENT && (unique || w->frame == FR_ROWS)));
}

/* Do the rows go out in the order `by` of the window all of them share? */
static bool goes_out_so(const Select *s, const ResultCol *rcs, const int *ref, const OrderTerm *by, int nby, bool parts) {
    if (s->distinct) return false;
    if (!s->norder) return true;
    const Expr *e = ref[0] >= 0 ? rcs[ref[0]].e : s->order[0].e;
    if (e->kind == EX_FUNC && e->win) { /* ORDER BY rn */
        const int kind = window_kind(e);
        return !parts && !s->order[0].desc && (kind == WK_ROW_NUMBER || (s->norder == 1 && (kind == WK_RANK || kind == WK_DENSE_RANK)));
    }
    if (s->norder > nby) return false;
    for (int i = 0; i < s->norder; i++) {
        OrderTerm o = s->order[i];
        if (ref[i] >= 0) o.e = rcs[ref[i]].e;
        if (!same_term(&o, &by[i])) return false;
    }
    return true;
}

const OrderTerm *window_terms(const WindowSpec *w, Arena *a) {
    OrderTerm *by = arena_alloc(a, sizeof *by * (size_t)(w->npart + w->norder + 1));
    for (int i = 0; i < w->npart; i++) by[i].e = w->part[i];
    for (int i = 0; i < w->norder; i++) by[w->npart + i] = w->order[i];
    return by;
}

bool window_need(const Select *s, const SourceList *sl, const ResultCol *rcs, const int *ref, const ExprList *wins,
                 int64_t limit, int64_t offset, Arena *a, WinNeed *need) {
    *need = (WinNeed){.first = -1};
    const bool some = limit > 0 && limit < FIRST_MOST && offset < FIRST_MOST;
    const Expr *rn = s->rn_most > 0 ? s->rn : NULL;
    if (rn && window_kind(rn) != WK_ROW_NUMBER && window_kind(rn) != WK_RANK) rn = NULL;
    if (!some && !rn) return false;
    const WindowSpec *w = wins->items[0]->win;
    for (size_t i = 1; i < wins->len; i++) {
        const WindowSpec *o = wins->items[i]->win;
        if (o->npart != w->npart || o->norder != w->norder) return false;
        for (int j = 0; j < w->npart; j++) {
            if (!same_value(o->part[j], w->part[j])) return false;
        }
        for (int j = 0; j < w->norder; j++) {
            if (!same_term(&o->order[j], &w->order[j])) return false;
        }
    }
    const bool unique = unique_order(sl, w->order, w->norder);
    for (size_t i = 0; i < wins->len; i++) {
        if (!looks_back(wins->items[i], unique)) return false;
    }
    need->npart = w->npart;
    need->nby = w->npart + w->norder;
    need->by = window_terms(w, a);
    if (some && goes_out_so(s, rcs, ref, need->by, need->nby, w->npart > 0)) need->first = limit + offset;
    if (rn && limit < 0) {
        need->ties = window_kind(rn) == WK_RANK;
        if (!w->npart && !need->ties && s->rn_most < FIRST_MOST) need->first = s->rn_most;
        else if (s->rn_most <= EACH_MOST) need->each = s->rn_most;
    }
    return need->first > 0 || need->each > 0;
}

/* ---- the first k rows of each partition ---- */

typedef struct Kept {
    Value *keys; /* the ORDER BY terms' */
    WinRow row;
} Kept;
typedef struct Part {
    Kept *v; /* sorted, equal ones as they came */
    size_t n, cap;
} Part;

typedef struct Parts {
    VEC(Part) all;
    HashMap by_key;
    StrBuf key;
    int64_t *ints; /* one integer key: open addressing, which[i] = the partition + 1 */
    uint32_t *which;
    size_t cap;
} Parts;

static size_t int_slot(const Parts *p, int64_t k) {
    size_t i = ((uint64_t)k * 0x9E3779B97F4A7C15ull >> 20) & (p->cap - 1);
    while (p->which[i] && p->ints[i] != k) i = (i + 1) & (p->cap - 1);
    return i;
}

static Part *part_of(Parts *p, const Value *keys, int n, Arena *a) {
    int64_t ik;
    if (n == 1 && intset_key(keys[0].type == VT_INT, keys[0].u.i, keys[0].type == VT_REAL, keys[0].u.r, &ik)) {
        if (2 * p->all.len >= p->cap) { /* (partitions with other keys count too: a little early) */
            const Parts was = *p;
            p->cap = was.cap ? was.cap * 2 : 256;
            p->ints = xcalloc(p->cap, sizeof *p->ints);
            p->which = xcalloc(p->cap, sizeof *p->which);
            for (size_t i = 0; i < was.cap; i++) {
                if (!was.which[i]) continue;
                const size_t to = int_slot(p, was.ints[i]);
                p->ints[to] = was.ints[i];
                p->which[to] = was.which[i];
            }
            free(was.ints);
            free(was.which);
        }
        const size_t i = int_slot(p, ik);
        if (!p->which[i]) {
            vec_push(&p->all, ((Part){0}));
            p->ints[i] = ik;
            p->which[i] = (uint32_t)p->all.len;
        }
        return &p->all.items[p->which[i] - 1];
    }
    distinct_key(&p->key, keys, n);
    void *at;
    if (!hm_get(&p->by_key, p->key.buf, p->key.len, &at)) {
        vec_push(&p->all, ((Part){0}));
        size_t *which = arena_alloc_raw(a, sizeof *which);
        *which = p->all.len - 1;
        hm_put(&p->by_key, p->key.buf, p->key.len, at = which);
    }
    return &p->all.items[*(size_t *)at];
}

/* The current row, whose ORDER BY values are keys, into p if it is among
 * the first k (ties: or equal to the k-th). */
static void part_add(Part *p, const SortSpec *by, const Value *keys, size_t k, bool ties, EvalCtx *ctx, int width) {
    if (p->n >= k) {
        const int c = compare_keys(by, keys, p->v[k - 1].keys);
        if (c > 0 || (c == 0 && !ties)) return;
    }
    Kept x = {0};
    Value *row = NULL;
    if (p->n >= k && !ties) { /* the last one goes: its room is this one's */
        x = p->v[--p->n];
        row = width ? (Value *)x.row.row : NULL;
    } else {
        x.keys = arena_alloc_raw(ctx->arena, sizeof(Value) * (size_t)(by->n + 1));
        if (width && ctx->row) row = arena_alloc_raw(ctx->arena, sizeof(Value) * (size_t)width);
    }
    if (by->n) memcpy(x.keys, keys, sizeof(Value) * (size_t)by->n);
    if (row) memcpy(row, ctx->row, sizeof(Value) * (size_t)width);
    x.row = (WinRow){row ? row : ctx->row, ctx->rowid, NULL};
    if (p->n == p->cap) {
        Kept *v = arena_alloc_raw(ctx->arena, sizeof *v * (p->cap * 2 + 1));
        if (p->n) memcpy(v, p->v, sizeof *v * p->n);
        p->v = v;
        p->cap = p->cap * 2 + 1;
    }
    size_t at = p->n++;
    for (; at > 0 && compare_keys(by, x.keys, p->v[at - 1].keys) < 0; at--) p->v[at] = p->v[at - 1];
    p->v[at] = x;
    while (ties && p->n > k && compare_keys(by, p->v[p->n - 1].keys, p->v[k - 1].keys) > 0) p->n--;
}

bool window_first_of_each(Select *s, const SourceList *sl, EvalCtx *ctx, const WinNeed *need, WinRows *rows) {
    Arena *a = ctx->arena;
    const int width = sl->n > 1 ? sl->width : 0;
    const SortSpec by = {need->by + need->npart, need->nby - need->npart};
    Value *keys = arena_alloc(a, sizeof *keys * (size_t)(need->nby + 1));
    Value *order = keys + need->npart;
    int *coll = arena_alloc(a, sizeof *coll * (size_t)(need->npart + 1));
    for (int i = 0; i < need->npart; i++) coll[i] = expr_collation(need->by[i].e);
    Parts parts = {0};
    hm_init(&parts.by_key, false);
    sb_init(&parts.key);
    bool ok = true;
    Scan sc;
    struct Nearest *near = nearest_begin(s, sl, ctx, need);
    if (!near) scan_to_sort(&sc, s, sl, ctx, need->by, need->nby);
    while (ok && (near ? nearest_next(near, &ok) : scan_next(&sc, &ok))) {
        bool keep = true;
        if (!near && !sc.exact) ok = scan_where_ok(&sc, ctx, s->where, &keep);
        if (!ok || !keep) continue;
        for (int i = 0; ok && i < need->nby; i++) ok = eval_expr(ctx, need->by[i].e, &keys[i]);
        for (int i = 0; ok && i < need->npart; i++) {
            if (coll[i] && keys[i].type == VT_TEXT) keys[i] = value_coll_key(a, keys[i], coll[i]);
        }
        if (ok) part_add(part_of(&parts, keys, need->npart, a), &by, order, (size_t)need->each, need->ties, ctx, width);
    }
    nearest_end(near);
    size_t n = 0;
    for (size_t i = 0; ok && i < parts.all.len; i++) {
        const Part *p = &parts.all.items[i];
        for (size_t j = 0; j < p->n; j++) vec_push(rows, p->v[j].row);
        n += p->n;
    }
    if (ok) plan_note(ctx->db, "WINDOW OVER THE FIRST %lld ROWS OF EACH PARTITION: %zu rows of %zu partitions", (long long)need->each, n, parts.all.len);
    vec_free(&parts.all);
    hm_free(&parts.by_key);
    sb_free(&parts.key);
    free(parts.ints);
    free(parts.which);
    return ok;
}
