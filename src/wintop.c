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
 * - of those only the ones that come first themselves: … WHERE rn = 1 ORDER
 *   BY distance LIMIT 10 (Select.rn_lead: the best chunk of each of the ten
 *   nearest documents): the first few dozen of all rows, more if that is not
 *   enough of them.
 *
 * All only if every window function of the query shares one window and
 * looks at no later row. The rows left are numbered as all of them would
 * be (window_finish). */
#include "nearcap.h"
#include "aggregate.h"
#include "cold.h"
#include "colexpr.h"
#include "functions.h"
#include "select_int.h"

#include <math.h>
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
    const WinNeed *need;
    SortSpec by;
    Value *keys; /* of the row that comes in */
    int *coll;   /* PARTITION BY's */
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

static void parts_begin(Parts *p, const WinNeed *need, Arena *a) {
    *p = (Parts){.need = need, .by = {need->by + need->npart, need->nby - need->npart}};
    p->keys = arena_alloc(a, sizeof *p->keys * (size_t)(need->nby + 1));
    p->coll = arena_alloc(a, sizeof *p->coll * (size_t)(need->npart + 1));
    for (int i = 0; i < need->npart; i++) p->coll[i] = expr_collation(need->by[i].e);
    hm_init(&p->by_key, false);
    sb_init(&p->key);
}

static void parts_end(Parts *p) {
    vec_free(&p->all);
    hm_free(&p->by_key);
    sb_free(&p->key);
    free(p->ints);
    free(p->which);
}

/* The current row into its partition. */
static bool parts_add(Parts *p, EvalCtx *ctx, int width) {
    const WinNeed *need = p->need;
    for (int i = 0; i < need->nby; i++) {
        if (!eval_expr(ctx, need->by[i].e, &p->keys[i])) return false;
        if (i < need->npart && p->coll[i] && p->keys[i].type == VT_TEXT) p->keys[i] = value_coll_key(ctx->arena, p->keys[i], p->coll[i]);
    }
    part_add(part_of(p, p->keys, need->npart, ctx->arena), &p->by, p->keys + need->npart, (size_t)need->each, need->ties, ctx, width);
    return true;
}

static size_t parts_rows(const Parts *p) {
    size_t n = 0;
    for (size_t i = 0; i < p->all.len; i++) n += p->all.items[i].n;
    return n;
}

/* The order `lead` that the query around it wants is the window's own: by the
 * same value, or by scores of the same distance. */
static bool leads_so(EvalCtx *ctx, const OrderTerm *lead, const OrderTerm *in) {
    if (nulls_first(lead) && !nulls_first(in)) return false; /* (the other way round: kept_before) */
    if (same_value(lead->e, in->e)) return lead->desc == in->desc;
    Score a, b;
    if (!score_of(ctx, lead->e, &a) || !score_of(ctx, in->e, &b) || a.agg || b.agg || !same_value(a.in, b.in)) return false;
    return (lead->desc == a.down) == (in->desc == b.down);
}

/* How many of the rows, the first of more, come before all that were left
 * out in the order `lead`: those that are not equal to the last one there.
 * 0: a NULL, which comes last there and first here. */
static bool kept_before(EvalCtx *ctx, const OrderTerm *lead, const WinRows *rows, size_t *n) {
    const SortSpec by = {lead, 1};
    Value last, v;
    *n = rows->len;
    for (size_t i = rows->len; i-- > 0;) {
        ctx->row = rows->items[i].row;
        ctx->rowid = rows->items[i].rowid;
        if (!eval_expr(ctx, lead->e, &v)) return false;
        if (i + 1 == rows->len) last = v;
        if (compare_keys(&by, &v, &last) != 0) break;
        *n = i;
    }
    if (!*n || nulls_first(lead)) return true;
    ctx->row = rows->items[0].row;
    ctx->rowid = rows->items[0].rowid;
    if (!eval_expr(ctx, lead->e, &v)) return false;
    if (v.type == VT_NULL) *n = 0;
    return true;
}

bool window_leads(const Select *s, EvalCtx *ctx, const WinNeed *need) {
    return s->rn_lead && need->first <= 0 && need->nby > need->npart && leads_so(ctx, s->lead, need->by + need->npart);
}

/* Tables still in the file have the rows that a scan asked for: not those of
 * the next one, which wants more. */
static void unfill(Select *s, const SourceList *sl, EvalCtx *ctx) {
    Scan sc;
    scan_init(&sc, sl, s->from, ctx);
    cold_unfill(&sc);
}

/* The first rows of all by the window's order, if they are enough for what
 * the query around it wants (*got; else all have to be read). */
static bool lead_rows(Select *s, const SourceList *sl, EvalCtx *ctx, const WinNeed *need, int width, Parts *parts, bool *got) {
    const OrderTerm *in = need->by + need->npart;
    size_t all = 1;
    *got = false;
    if (!window_leads(s, ctx, need) || !reads_large(sl)) return true; /* (of a small table it shows which of equal rows came first) */
    for (int k = 0; k < sl->n; k++) {
        const size_t len = table_rows(sl->src[k].t);
        all = len > all ? len : all;
    }
    WinRows rows = {0};
    bool ok = true;
    for (size_t take = (size_t)(s->rn_lead * need->each) * 4 + 32; ok && !*got && take <= all / 8; take *= 8) {
        size_t n = 0;
        if (rows.len) unfill(s, sl, ctx);
        rows.len = 0;
        ok = select_first_rows(s, sl, ctx, in, need->nby - need->npart, (int64_t)take, &rows);
        const bool whole = ok && rows.len < take;
        if (whole) n = rows.len;
        else ok = ok && kept_before(ctx, s->lead, &rows, &n);
        if (!n && !whole) break;
        parts_end(parts);
        parts_begin(parts, need, ctx->arena);
        for (size_t i = 0; ok && i < n; i++) {
            ctx->row = rows.items[i].row;
            ctx->rowid = rows.items[i].rowid;
            ok = parts_add(parts, ctx, width);
        }
        *got = ok && (whole || parts_rows(parts) >= (size_t)s->rn_lead);
        if (*got && !whole) *s->rn_cut = true;
    }
    if (rows.len && !*got) unfill(s, sl, ctx);
    vec_free(&rows);
    return ok;
}

/* The first row of each partition, from the copies of its number and of what
 * orders it, or that computed a block at a time (the distance of all chunks,
 * the nearest of each document): of t's rows pos[0 .. m), NULL: of all. False:
 * not so, nothing done. */
static bool first_by_copies(Table *t, EvalCtx *ctx, const WinNeed *need, const uint32_t *pos, size_t m, WinRows *rows) {
    enum { LEAST = 1024, SPREAD = 4 };
    const Expr *part = need->by[0].e, *e = need->by[1].e;
    const size_t n = t->rows.len;
    ColView id, by;
    if (m < LEAST || part->kind != EX_COLUMN || part->depth || part->col < 0 || part->col >= t->ncols || expr_collation(e)) return false;
    const bool most = m * 2 >= n;
    if (!(most ? colcache_view(t, part->col, &id) : colcache_view_cheap(t, part->col, m, &id))) return false;
    int64_t lo = INT64_MAX, hi = INT64_MIN;
    for (size_t i = 0; i < m; i++) {
        const size_t p = pos ? pos[i] : i;
        if (id.kind[p] != 1) return false;
        lo = id.iv[p] < lo ? id.iv[p] : lo;
        hi = id.iv[p] > hi ? id.iv[p] : hi;
    }
    const uint64_t span = (uint64_t)hi - (uint64_t)lo;
    if (span > (uint64_t)m * SPREAD + LEAST) return false;
    if (e->kind == EX_COLUMN) {
        if (e->depth || e->col < 0 || e->col >= t->ncols || !(most ? colcache_view(t, e->col, &by) : colcache_view_cheap(t, e->col, m, &by))) return false;
    } else {
        const ColExpr *x = colexpr_of(ctx, e, t, m);
        if (!x || x->text != -1 || !(x->ndist || most) || !colexpr_view(ctx, x, t, pos, m, &by)) return false;
    }
    typedef struct Best {
        double key;
        uint32_t at;
    } Best;
    uint32_t *which = arena_alloc(ctx->arena, sizeof *which * (size_t)(span + 1)); /* (1 + its place in best) */
    Best *best = arena_alloc_raw(ctx->arena, sizeof *best * (size_t)(span < m ? span + 1 : m));
    size_t have = 0;
    const double none = nulls_first(&need->by[1]) ? -INFINITY : INFINITY;
    for (size_t i = 0; i < m; i++) {
        const size_t p = pos ? pos[i] : i;
        double key = none;
        if (by.kind[p] == 1) {
            key = (double)by.iv[p];
            if (!(fabs(key) < 0x1p53)) return false; /* (not to be told from its neighbours) */
        } else if (by.kind[p] == 2) {
            memcpy(&key, &by.iv[p], sizeof key);
            if (!isfinite(key)) return false;
        } else if (by.kind[p]) {
            return false;
        }
        if (by.kind[p] && need->by[1].desc) key = -key;
        uint32_t *w = &which[(uint64_t)id.iv[p] - (uint64_t)lo];
        if (!*w) {
            best[have++] = (Best){key, (uint32_t)p};
            *w = (uint32_t)have;
        } else if (key < best[*w - 1].key) {
            best[*w - 1] = (Best){key, (uint32_t)p};
        }
    }
    vec_reserve(rows, rows->len + have);
    for (size_t i = 0; i < have; i++) {
        const Row *r = t->rows.items[best[i].at];
        vec_push(rows, ((WinRow){r->vals, r->rowid, NULL}));
    }
    return true;
}

/* … of all rows of the scan (one table). *done: they are in rows; else the
 * positions of its rows are in *pos (NULL: not even that was begun). */
static bool first_of_scan(Scan *sc, Select *s, const WinNeed *need, WinRows *rows, uint32_t **pos, size_t *m, bool *done) {
    Table *t = sc->sl->src[0].t;
    EvalCtx *ctx = sc->ctx;
    const size_t n = t->rows.len;
    const Db *db = ctx->db;
    *done = false;
    *pos = NULL;
    if (need->each != 1 || need->ties || need->npart != 1 || need->nby != 2 || !colcache_on() || t->fts || t->gen || t->stream || sc->reverse || sc->done || sc->failed ||
        n >= CC_UNDECIDED || !db || db->dry) return true;
    if (!s->where && !sc->ix && !sc->narrowed) {
        *done = first_by_copies(t, ctx, need, NULL, n, rows);
        return true;
    }
    *pos = arena_alloc_raw(ctx->arena, sizeof **pos * (n + 1));
    *m = 0;
    bool ok = true;
    while (ok && scan_next(sc, &ok)) {
        bool keep = true;
        if (!sc->exact) ok = scan_where_ok(sc, ctx, s->where, &keep);
        if (ok && keep && *m < n) (*pos)[(*m)++] = (uint32_t)sc->cur;
    }
    *done = ok && first_by_copies(t, ctx, need, *pos, *m, rows);
    return ok;
}

bool window_first_of_each(Select *s, const SourceList *sl, EvalCtx *ctx, const WinNeed *need, WinRows *rows) {
    const int width = sl->n > 1 ? sl->width : 0;
    Expr *const where = s->where;
    Parts parts;
    parts_begin(&parts, need, ctx->arena);
    bool got;
    bool ok = lead_rows(s, sl, ctx, need, width, &parts, &got);
    if (ok && !got) {
        parts_end(&parts);
        parts_begin(&parts, need, ctx->arena);
        Scan sc;
        struct Nearest *near = nearest_begin(s, sl, ctx, need);
        uint32_t *pos = NULL;
        size_t m = 0;
        bool done = false;
        s->where = near ? s->where : (Expr *)near_partners(s, sl, ctx, need);
        if (!near) scan_to_sort(&sc, s, sl, ctx, need->by, need->nby);
        if (!near && sl->n == 1) ok = first_of_scan(&sc, s, need, rows, &pos, &m, &done);
        for (size_t i = 0; ok && !done && i < m; i++) {
            const Row *r = sl->src[0].t->rows.items[pos[i]];
            ctx->row = r->vals;
            ctx->rowid = r->rowid;
            ok = parts_add(&parts, ctx, width);
        }
        if (done) {
            s->where = where;
            nearest_end(near);
            parts_end(&parts);
            plan_note(ctx->db, "WINDOW OVER THE FIRST ROW OF EACH PARTITION, BY COLUMN COPIES: %zu partitions", rows->len);
            return ok;
        }
        while (ok && !pos && (near ? nearest_next(near, &ok) : scan_next(&sc, &ok))) {
            bool keep = true;
            if (!near && !sc.exact) ok = scan_where_ok(&sc, ctx, s->where, &keep);
            if (ok && keep) ok = parts_add(&parts, ctx, width);
        }
        nearest_end(near);
        s->where = where;
    }
    for (size_t i = 0; ok && i < parts.all.len; i++) {
        const Part *p = &parts.all.items[i];
        for (size_t j = 0; j < p->n; j++) vec_push(rows, p->v[j].row);
    }
    if (ok) plan_note(ctx->db, "WINDOW OVER THE FIRST %lld ROWS OF EACH PARTITION: %zu rows of %zu partitions", (long long)need->each, parts_rows(&parts), parts.all.len);
    parts_end(&parts);
    return ok;
}
