/* Window functions (row_number, rank, dense_rank, percent_rank,
 * cume_dist, ntile, lag/lead, first/last/nth_value, aggregates over
 * frames): see select_int.h. All rows passing WHERE are kept (table rows
 * by pointer, join rows copied). As in SQLite, windows are done from the
 * last to the first (functions of the same one together), each a stable sort (PARTITION BY, ORDER BY) of the
 * order the previous one left (at first arrival order); the numbers are
 * written per row, and the rows go through the usual collector in the
 * final order (the first window's) with ctx->win_vals set. */
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "aggregate.h"
#include "select_int.h"

static const Value *win_keys(const void *ud, uint32_t at) { return ((const Value *const *)ud)[at]; }

/* The rows idx[0..n) by their keys (partition keys, then order keys);
 * equal ones stay as they are. */
static void win_sort(size_t *idx, size_t n, const Value *const *keys, const OrderTerm *terms, int nk) {
    KeyAt *a = xmalloc(sizeof *a * (n + 1));
    for (size_t i = 0; i < n; i++) a[i].at = (uint32_t)idx[i];
    sort_by_terms((KeySort){.vals = win_keys, .ud = keys}, terms, nk, a, n);
    for (size_t i = 0; i < n; i++) idx[i] = a[i].at;
    free(a);
}

int window_kind(const Expr *call) {
    static const char *const names[] = {"row_number", "rank",  "dense_rank",  "percent_rank", "cume_dist", "ntile",
                                        "lag",        "lead",  "first_value", "last_value",   "nth_value"};
    const char *name = call->name;
    for (int i = 0; i < 11; i++) {
        if (ascii_casecmp_n(name, strlen(name), names[i], strlen(names[i])) == 0) return i;
    }
    return aggregate_kind(call) != AGG_NONE ? WK_AGG : WK_ROW_NUMBER;
}

/* The frame of a window function: a number for each kind. The ranks and the
 * like have one of their own in SQLite, whatever the window says (*own). */
static int frame_of(const Expr *call, bool *own) {
    enum { UP = FB_UNBOUNDED_PRECEDING, ROW = FB_CURRENT, END = FB_UNBOUNDED_FOLLOWING };
    const WindowSpec *w = call->win;
    int frame = w->frame ? w->frame : FR_RANGE, start = w->frame ? w->fstart : UP, end = w->frame ? w->fend : ROW, exclude = w->exclude;
    switch (window_kind(call)) {
    case WK_ROW_NUMBER: case WK_LAG: frame = FR_ROWS, start = UP, end = ROW; break;
    case WK_RANK: case WK_DENSE_RANK: frame = FR_RANGE, start = UP, end = ROW; break;
    case WK_PERCENT_RANK: frame = FR_GROUPS, start = ROW, end = END; break;
    case WK_CUME_DIST: frame = FR_GROUPS, start = FB_FOLLOWING, end = END; break;
    case WK_NTILE: frame = FR_ROWS, start = ROW, end = END; break;
    case WK_LEAD: frame = FR_ROWS, start = UP, end = END; break;
    default: *own = false; return ((frame * 8 + start) * 8 + end) * 8 + exclude;
    }
    *own = true;
    return ((frame * 8 + start) * 8 + end) * 8;
}

/* Are the windows of two calls one for SQLite (sqlite3WindowCompare)? */
static bool same_window(const Expr *a, const Expr *b) {
    const WindowSpec *x = a->win, *y = b->win;
    bool owna, ownb;
    if (x->npart != y->npart || x->norder != y->norder || frame_of(a, &owna) != frame_of(b, &ownb)) return false;
    const Expr *from[2] = {owna ? NULL : x->fstart_n, ownb ? NULL : y->fstart_n}, *to[2] = {owna ? NULL : x->fend_n, ownb ? NULL : y->fend_n}; /* (n of n PRECEDING) */
    if (!expr_alike(from[0], from[1]) || !expr_alike(to[0], to[1])) return false;
    for (int i = 0; i < x->npart; i++) {
        if (!expr_alike(x->part[i], y->part[i])) return false;
    }
    for (int i = 0; i < x->norder; i++) {
        if (x->order[i].desc != y->order[i].desc || x->order[i].nulls != y->order[i].nulls || !expr_alike(x->order[i].e, y->order[i].e)) return false;
    }
    return true;
}

const WindowSpec *window_first(const ExprList *wins, size_t *seq, bool *again) {
    size_t n = 0;
    const WindowSpec *first = NULL;
    for (size_t w = wins->len; w-- > 0;) {
        const WindowSpec *win = wins->items[w]->win;
        bool known = false;
        for (size_t i = 0; i < w && !known; i++) known = same_window(wins->items[i], wins->items[w]);
        if (known) continue;
        if (!first) first = win;
        for (size_t i = w; seq && i < wins->len; i++) {
            if (i > w && !same_window(wins->items[i], wins->items[w])) continue;
            again[n] = i > w;
            seq[n++] = i;
        }
    }
    return first;
}

/* One input row of the window step: a scan row, or a group (agg set). */
/* (WinRow: select_int.h) */

static void win_set(EvalCtx *ctx, const WinRow *r) {
    ctx->row = r->row;
    ctx->rowid = r->rowid;
    ctx->agg_vals = r->agg;
}

/* lag/lead offset (2nd argument, default 1) of the current row: false
 * when it is NULL or not a whole number (the result is then NULL). */
static bool win_offset(EvalCtx *ctx, const Expr *call, int64_t *off, bool *ok) {
    *off = 1;
    if (call->nargs < 2) return true;
    Value v;
    if (!(*ok = eval_expr(ctx, call->args[1], &v))) return false;
    v = value_to_numeric(v);
    if (v.type == VT_INT) *off = v.u.i;
    else if (v.type == VT_REAL && v.u.r == (double)(int64_t)v.u.r) *off = (int64_t)v.u.r;
    else return false;
    return true;
}

/* The value of a value function (lag, lead, first/last/nth_value) for the
 * j-th row of the partition idx[ps..pe), whose peers end at peer_end
 * (frame: partition start to the last peer, as SQLite's default). */
static bool win_value(EvalCtx *ctx, const Expr *call, int kind, const WinRow *rows, const size_t *idx, size_t ps,
                      size_t pe, size_t j, size_t peer_end, Value *out) {
    bool ok = true;
    *out = v_null();
    int64_t at = -1; /* position in idx of the row to read, -1 = none */
    win_set(ctx, &rows[idx[j]]);
    if (kind == WK_LAG || kind == WK_LEAD) {
        int64_t off;
        if (!win_offset(ctx, call, &off, &ok)) return ok;
        int64_t t = (int64_t)j + (kind == WK_LAG ? -off : off);
        if (t >= (int64_t)ps && t < (int64_t)pe) at = t;
        else if (call->nargs > 2) return eval_expr(ctx, call->args[2], out);
    } else if (kind == WK_FIRST_VALUE) {
        at = (int64_t)ps;
    } else if (kind == WK_LAST_VALUE) {
        at = (int64_t)peer_end - 1;
    } else {
        Value n;
        if (!eval_expr(ctx, call->args[1], &n)) return false;
        n = value_to_numeric(n);
        int64_t k = n.type == VT_INT ? n.u.i : n.type == VT_REAL && n.u.r == (double)(int64_t)n.u.r ? (int64_t)n.u.r : 0;
        if (k <= 0) {
            db_error(ctx->err, "syntax_error", call->off, "second argument to nth_value must be a positive integer");
            db_error_hint(ctx->err, "nth_value(x, n) reads the n-th row of the frame; n must be 1 or more");
            return false;
        }
        if (k <= (int64_t)(peer_end - ps)) at = (int64_t)ps + k - 1;
    }
    if (at < 0) return true;
    win_set(ctx, &rows[idx[at]]);
    return eval_expr(ctx, call->args[0], out);
}

/* A frame offset (n PRECEDING / FOLLOWING): a non-negative integer (ROWS,
 * GROUPS) or number (RANGE), as SQLite checks it. */
static bool frame_offset(EvalCtx *ctx, const WindowSpec *win, const Expr *n, bool start, double *out) {
    Value v;
    if (!eval_expr(ctx, n, &v)) return false;
    v = value_to_numeric(v);
    bool range = win->frame == FR_RANGE;
    bool good = (v.type == VT_INT && v.u.i >= 0) ||
                (range && v.type == VT_REAL && v.u.r >= 0) ||
                (!range && v.type == VT_REAL && v.u.r >= 0 && v.u.r == (double)(int64_t)v.u.r);
    if (!good) {
        db_error(ctx->err, "syntax_error", n->off, "frame %s offset must be a non-negative %s", start ? "starting" : "ending",
                 range ? "number" : "integer");
        db_error_hint(ctx->err, "e.g. ROWS BETWEEN 2 PRECEDING AND CURRENT ROW");
        return false;
    }
    *out = v.type == VT_INT ? (double)v.u.i : v.u.r;
    return true;
}

/* Value of a RANGE bound: the first (lo) or one past the last row of the
 * partition idx[ps..pe) whose key is within off of row j's (the single
 * ORDER BY term; keys that are not numbers only reach their equals,
 * [gs, ge)). The rows are sorted by it. */
static size_t range_edge(const Value *const *keys, const size_t *idx, size_t ps, size_t pe, size_t j, int col,
                         const OrderTerm *ot, double off, bool lo, bool preceding, size_t gs, size_t ge) {
    bool desc = ot->desc;
    bool nulls_first = ot->nulls ? ot->nulls == 1 : !desc;
    Value kj = keys[idx[j]][col];
    if (kj.type != VT_INT && kj.type != VT_REAL) return lo ? gs : ge;
    double c = kj.type == VT_INT ? (double)kj.u.i : kj.u.r;
    /* the bound's value: earlier rows (PRECEDING) are smaller ascending */
    double bound = (preceding != desc) ? c - off : c + off;
    while (ps < pe) {
        const size_t x = ps + (pe - ps) / 2;
        Value v = keys[idx[x]][col];
        bool num = v.type == VT_INT || v.type == VT_REAL;
        double d = !num ? 0 : v.type == VT_INT ? (double)v.u.i : v.u.r;
        /* position of v relative to bound in the window's order */
        int after = num ? (desc ? (d < bound) - (d > bound) : (d > bound) - (d < bound))
                    : v.type == VT_NULL ? (nulls_first ? -1 : 1)
                                        : (desc ? -1 : 1); /* (text and blobs sort after numbers) */
        if (lo ? after >= 0 : after > 0) pe = x;
        else ps = x + 1;
    }
    return pe;
}

/* The frames of the partition idx[ps..pe) (sorted by the window's keys):
 * row ps + i's frame is [fs[i], fe[i]), its peers [gs[i], ge[i]).
 * SQLite's default without a frame clause: the partition up to the row's
 * last peer (all of it without ORDER BY). False on a bad offset. */
typedef struct Frames {
    size_t *fs, *fe, *gs, *ge;
    bool grows; /* every frame starts at ps and the ends do not go back */
    bool moves; /* neither the starts nor the ends go back */
} Frames;

static bool frame_bounds(EvalCtx *ctx, const WindowSpec *win, const size_t *idx, const Value *const *keys, size_t ps,
                         size_t pe, Frames *f) {
    Arena *a = ctx->arena;
    size_t n = pe - ps;
    SortSpec peers = {win->order, win->norder};
    f->fs = arena_alloc_raw(a, sizeof(size_t) * (n + 1));
    f->fe = arena_alloc_raw(a, sizeof(size_t) * (n + 1));
    f->gs = arena_alloc_raw(a, sizeof(size_t) * (n + 1));
    f->ge = arena_alloc_raw(a, sizeof(size_t) * (n + 1));
    size_t *gfirst = arena_alloc_raw(a, sizeof(size_t) * (n + 2)), *gi = arena_alloc_raw(a, sizeof(size_t) * (n + 1));
    size_t ng = 0;
    for (size_t j = ps; j < pe;) {
        size_t e = j + 1;
        while (e < pe && compare_keys(&peers, keys[idx[e]] + win->npart, keys[idx[j]] + win->npart) == 0) e++;
        gfirst[ng] = j;
        for (size_t x = j; x < e; x++) f->gs[x - ps] = j, f->ge[x - ps] = e, gi[x - ps] = ng;
        ng++;
        j = e;
    }
    gfirst[ng] = pe;
    double so = 0, eo = 0;
    if ((win->fstart == FB_PRECEDING || win->fstart == FB_FOLLOWING) && !frame_offset(ctx, win, win->fstart_n, true, &so)) {
        return false;
    }
    if ((win->fend == FB_PRECEDING || win->fend == FB_FOLLOWING) && !frame_offset(ctx, win, win->fend_n, false, &eo)) {
        return false;
    }
    int fstart = win->frame ? win->fstart : FB_UNBOUNDED_PRECEDING, fend = win->frame ? win->fend : FB_CURRENT;
    int frame = win->frame ? win->frame : FR_RANGE;
    f->grows = fstart == FB_UNBOUNDED_PRECEDING;
    f->moves = true;
    const OrderTerm *ot = win->norder ? &win->order[0] : NULL;
    for (size_t j = ps; j < pe; j++) {
        size_t i = j - ps, fs = ps, fe = pe;
        int64_t g = (int64_t)gi[i];
        switch (fstart) { /* first row of the frame */
        case FB_UNBOUNDED_PRECEDING: fs = ps; break;
        case FB_CURRENT: fs = frame == FR_ROWS ? j : f->gs[i]; break;
        case FB_PRECEDING:
            if (frame == FR_ROWS) fs = (double)(j - ps) >= so ? j - (size_t)so : ps;
            else if (frame == FR_GROUPS) fs = (double)g >= so ? gfirst[g - (int64_t)so] : ps;
            else fs = range_edge(keys, idx, ps, pe, j, win->npart, ot, so, true, true, f->gs[i], f->ge[i]);
            break;
        default: /* FOLLOWING */
            if (frame == FR_ROWS) fs = (double)(pe - j) > so ? j + (size_t)so : pe;
            else if (frame == FR_GROUPS) fs = (double)(ng - (size_t)g) > so ? gfirst[g + (int64_t)so] : pe;
            else fs = range_edge(keys, idx, ps, pe, j, win->npart, ot, so, true, false, f->gs[i], f->ge[i]);
            break;
        }
        switch (fend) { /* one past the last row */
        case FB_UNBOUNDED_FOLLOWING: fe = pe; break;
        case FB_CURRENT: fe = frame == FR_ROWS ? j + 1 : f->ge[i]; break;
        case FB_FOLLOWING:
            if (frame == FR_ROWS) fe = (double)(pe - j - 1) > eo ? j + 1 + (size_t)eo : pe;
            else if (frame == FR_GROUPS) fe = (double)(ng - 1 - (size_t)g) > eo ? gfirst[g + (int64_t)eo + 1] : pe;
            else fe = range_edge(keys, idx, ps, pe, j, win->npart, ot, eo, false, false, f->gs[i], f->ge[i]);
            break;
        default: /* PRECEDING */
            if (frame == FR_ROWS) fe = (double)(j - ps) >= eo ? j + 1 - (size_t)eo : ps;
            else if (frame == FR_GROUPS) fe = (double)g >= eo ? gfirst[g - (int64_t)eo + 1] : ps;
            else fe = range_edge(keys, idx, ps, pe, j, win->npart, ot, eo, false, true, f->gs[i], f->ge[i]);
            break;
        }
        f->fs[i] = fs;
        f->fe[i] = fe;
        if (i && fe < f->fe[i - 1]) f->grows = f->moves = false;
        if (i && fs < f->fs[i - 1]) f->moves = false;
    }
    return true;
}

/* Whether row x of the frame is left out for row j (EXCLUDE). */
static bool frame_excluded(const WindowSpec *win, const Frames *f, size_t ps, size_t x, size_t j) {
    if (!win->exclude) return false;
    bool peer = f->gs[x - ps] == f->gs[j - ps];
    return (win->exclude == FX_CURRENT_ROW && x == j) || (win->exclude == FX_GROUP && peer) ||
           (win->exclude == FX_TIES && peer && x != j);
}

/* min or max over frames that move on: the values that can still be the
 * answer wait in a queue, the best at its front (of equals the last, as from
 * SQLite: 1 and then 1.0 give 1.0). */
static bool win_moving_best(EvalCtx *ctx, const Expr *call, bool max, const WinRow *rows, const size_t *idx, size_t ps, size_t pe,
                            const Frames *f, Value *wvals, size_t nw, size_t w) {
    const int coll = expr_collation(call->args[0]);
    Value *v = arena_alloc_raw(ctx->arena, sizeof *v * (pe - ps + 1));
    size_t *q = arena_alloc_raw(ctx->arena, sizeof *q * (pe - ps + 1)), head = 0, tail = 0, added = ps;
    for (size_t j = ps; j < pe; j++) {
        const size_t i = j - ps;
        for (; added < f->fe[i]; added++) {
            Value *x = &v[added - ps];
            win_set(ctx, &rows[idx[added]]);
            if (!eval_expr(ctx, call->args[0], x)) return false;
            if (x->type == VT_NULL) continue;
            while (tail > head) {
                const int c = value_compare_coll(v[q[tail - 1] - ps], *x, coll);
                if (max ? c > 0 : c < 0) break;
                tail--;
            }
            q[tail++] = added;
        }
        while (head < tail && q[head] < f->fs[i]) head++;
        wvals[idx[j] * nw + w] = head < tail && f->fs[i] < f->fe[i] ? v[q[head] - ps] : v_null();
    }
    return true;
}

/* An aggregate OVER (…) for the partition idx[ps..pe): per row, the
 * aggregate of its frame, into wvals[row * nw + w]. Frames that all start
 * at the partition's start grow one aggregate; where they move on, the
 * rows left behind are taken out of it again if that can be done; others
 * are computed per row. */
static bool win_aggregate(EvalCtx *ctx, const Expr *call, const WindowSpec *win, const WinRow *rows,
                          const size_t *idx, const Value *const *keys, size_t ps, size_t pe, Value *wvals, size_t nw,
                          size_t w) {
    Arena *a = ctx->arena;
    AggKind kind = aggregate_kind(call);
    Frames f;
    if (!frame_bounds(ctx, win, idx, keys, ps, pe, &f)) return false;
    bool grows = f.grows && win->exclude == FX_NO_OTHERS && !call->nagg_order;
    const bool moves = !grows && f.moves && win->exclude == FX_NO_OTHERS;
    if (moves && (kind == AGG_MIN || kind == AGG_MAX)) return win_moving_best(ctx, call, kind == AGG_MAX, rows, idx, ps, pe, &f, wvals, nw, w);
    const bool back = moves && agg_unsteps(kind, call);
    AggState *st = arena_alloc(a, sizeof(AggState));
    size_t added = ps, out = ps;
    for (size_t j = ps; j < pe; j++) {
        size_t i = j - ps;
        if (back) {
            for (; win->fstart == FB_FOLLOWING && added < f.fe[i]; added++) { /* (as in SQLite: here new rows come in before old ones go, also those that no frame has) */
                win_set(ctx, &rows[idx[added]]);
                if (!agg_step(st, kind, call, ctx)) return false;
            }
            for (; out < f.fs[i] && out < added; out++) {
                win_set(ctx, &rows[idx[out]]);
                if (!agg_unstep(st, kind, call, ctx)) return false;
            }
            if (win->fstart != FB_FOLLOWING && out < f.fs[i]) out = added = f.fs[i]; /* (empty: 1 PRECEDING AND 3 PRECEDING) */
        } else if (!grows) {
            memset(st, 0, sizeof *st);
            added = f.fs[i];
        }
        for (; added < f.fe[i]; added++) {
            if (!grows && frame_excluded(win, &f, ps, added, j)) continue;
            win_set(ctx, &rows[idx[added]]);
            if (!agg_step(st, kind, call, ctx)) return false;
        }
        Value v;
        win_set(ctx, &rows[idx[j]]);
        if (!agg_final(st, kind, call, ctx, &v)) return false;
        if (v.type == VT_TEXT || v.type == VT_BLOB) v = value_copy(a, v); /* (the buffer grows on) */
        wvals[idx[j] * nw + w] = v;
    }
    return true;
}

/* first_value / last_value / nth_value with an explicit frame: the
 * frame's first, last or n-th row (EXCLUDE leaves rows out). */
static bool win_framed_value(EvalCtx *ctx, const Expr *call, int kind, const WindowSpec *win, const WinRow *rows,
                             const size_t *idx, const Value *const *keys, size_t ps, size_t pe, Value *wvals,
                             size_t nw, size_t w) {
    Frames f;
    if (!frame_bounds(ctx, win, idx, keys, ps, pe, &f)) return false;
    for (size_t j = ps; j < pe; j++) {
        size_t i = j - ps;
        int64_t want = 1, at = -1;
        win_set(ctx, &rows[idx[j]]);
        if (kind == WK_NTH_VALUE) {
            Value nv;
            if (!eval_expr(ctx, call->args[1], &nv)) return false;
            nv = value_to_numeric(nv);
            want = nv.type == VT_INT ? nv.u.i : nv.type == VT_REAL && nv.u.r == (double)(int64_t)nv.u.r ? (int64_t)nv.u.r : 0;
            if (want <= 0) {
                db_error(ctx->err, "syntax_error", call->off, "second argument to nth_value must be a positive integer");
                db_error_hint(ctx->err, "nth_value(x, n) reads the n-th row of the frame; n must be 1 or more");
                return false;
            }
        }
        if (kind == WK_LAST_VALUE) {
            for (size_t x = f.fe[i]; x-- > f.fs[i] && at < 0;) {
                if (!frame_excluded(win, &f, ps, x, j)) at = (int64_t)x;
            }
        } else {
            int64_t seen = 0;
            for (size_t x = f.fs[i]; x < f.fe[i] && at < 0; x++) {
                if (!frame_excluded(win, &f, ps, x, j) && ++seen == want) at = (int64_t)x;
            }
        }
        Value v = v_null();
        if (at >= 0) {
            win_set(ctx, &rows[idx[at]]);
            if (!eval_expr(ctx, call->args[0], &v)) return false;
        }
        wvals[idx[j] * nw + w] = v;
    }
    return true;
}

/* Computes the window values of n rows and sends the rows through the
 * collector (ORDER BY, DISTINCT, LIMIT) to sink. */
bool window_finish(Select *s, ResultCol *rcs, int ncols, int *ref, EvalCtx *ctx, ExprList *wins,
                          const WinRow *rows, size_t n, int64_t limit, int64_t offset, RowSink *sink) {
    Arena *a = ctx->arena;
    bool ok = true;
    size_t nw = wins->len;
    Value *wvals = arena_alloc_raw(a, sizeof(Value) * (n * nw + 1));
    size_t *idx = arena_alloc_raw(a, sizeof(size_t) * (n + 1));
    const Value **keys = arena_alloc_raw(a, sizeof(Value *) * (n + 1));
    size_t *ord = arena_alloc_raw(a, sizeof(size_t) * (n + 1)), *pos = arena_alloc_raw(a, sizeof(size_t) * (n + 1));
    for (size_t r = 0; r < n; r++) ord[r] = pos[r] = r;
    size_t *seq = arena_alloc_raw(a, sizeof(size_t) * nw);
    bool *again = arena_alloc_raw(a, sizeof(bool) * nw);
    window_first(wins, seq, again);
    for (size_t q = 0; ok && q < nw; q++) {
        const size_t w = seq[q];
        const WindowSpec *win = wins->items[w]->win;
        int nk = win->npart + win->norder;
        const OrderTerm *terms = window_terms(win, a);
        for (size_t r = 0; ok && r < n && !again[q]; r++) {
            win_set(ctx, &rows[r]);
            Value *k = arena_alloc_raw(a, sizeof(Value) * (size_t)(nk + 1));
            for (int i = 0; ok && i < nk; i++) ok = eval_expr(ctx, terms[i].e, &k[i]);
            keys[r] = k;
            idx[r] = ord[r];
        }
        if (!ok) break;
        if (!again[q]) win_sort(idx, n, keys, terms, nk);
        const Expr *call = wins->items[w];
        int kind = window_kind(call);
        SortSpec part = {terms, win->npart}, peers = {terms + win->npart, win->norder};
        for (size_t ps = 0, pe; ok && ps < n; ps = pe) {
            /* one partition: idx[ps..pe) */
            for (pe = ps + 1; pe < n && compare_keys(&part, keys[idx[pe]], keys[idx[ps]]) == 0; pe++) {}
            int64_t total = (int64_t)(pe - ps), rank = 0, dense = 0, tiles = 0;
            size_t peer_end = ps;
            if (kind == WK_NTILE) {
                Value t;
                win_set(ctx, &rows[idx[ps]]);
                if (!(ok = eval_expr(ctx, call->args[0], &t))) break;
                Value ti = value_to_numeric(t);
                tiles = ti.type == VT_INT ? ti.u.i : ti.type == VT_REAL ? (int64_t)ti.u.r : 0;
                if (tiles <= 0) {
                    ok = db_error(ctx->err, "syntax_error", call->off, "argument of ntile must be a positive integer");
                    db_error_hint(ctx->err, "ntile(n) splits each partition into n groups; n must be 1 or more");
                    break;
                }
            }
            if (kind == WK_AGG) {
                if (!(ok = win_aggregate(ctx, call, win, rows, idx, keys, ps, pe, wvals, nw, w))) break;
                continue;
            }
            if (win->frame && (kind == WK_FIRST_VALUE || kind == WK_LAST_VALUE || kind == WK_NTH_VALUE)) {
                if (!(ok = win_framed_value(ctx, call, kind, win, rows, idx, keys, ps, pe, wvals, nw, w))) break;
                continue;
            }
            for (size_t j = ps; j < pe; j++) {
                const Value *k = keys[idx[j]] + win->npart;
                int64_t number = (int64_t)(j - ps) + 1;
                if (j == ps || compare_keys(&peers, k, keys[idx[j - 1]] + win->npart) != 0) {
                    rank = number;
                    dense++;
                    for (peer_end = j + 1; peer_end < pe && compare_keys(&peers, keys[idx[peer_end]] + win->npart, k) == 0;
                         peer_end++) {}
                }
                Value v;
                if (kind >= WK_LAG) {
                    if (!(ok = win_value(ctx, call, kind, rows, idx, ps, pe, j, peer_end, &v))) break;
                    wvals[idx[j] * nw + w] = v;
                    continue;
                }
                switch (kind) {
                case WK_ROW_NUMBER: v = v_int(number); break;
                case WK_RANK: v = v_int(rank); break;
                case WK_DENSE_RANK: v = v_int(dense); break;
                case WK_PERCENT_RANK: v = v_real(total > 1 ? (double)(rank - 1) / (double)(total - 1) : 0.0); break;
                case WK_CUME_DIST: v = v_real((double)(peer_end - ps) / (double)total); break;
                default: { /* ntile, as SQLite's: the first total % tiles groups get one row more */
                    int64_t size = total / tiles, row = number - 1;
                    if (size == 0) {
                        v = v_int(number);
                    } else {
                        int64_t large = total - tiles * size, small_from = large * (size + 1);
                        v = v_int(row < small_from ? 1 + row / (size + 1) : 1 + large + (row - small_from) / size);
                    }
                    break;
                }
                }
                wvals[idx[j] * nw + w] = v;
            }
        }
        if (!ok) break;
        for (size_t i = 0; i < n && !again[q]; i++) {
            ord[i] = idx[i];
            pos[idx[i]] = i;
        }
    }
    if (ok) {
        Collector c;
        collector_init(&c, s, rcs, ncols, ref, ctx, limit, offset);
        for (size_t i = 0; ok && i < n; i++) {
            size_t r = ord[i];
            win_set(ctx, &rows[r]);
            ctx->win_vals = wvals + r * nw;
            ok = collect_row(&c);
        }
        ctx->win_vals = NULL;
        ctx->agg_vals = NULL;
        if (ok) ok = collector_finish(&c, limit, offset, sink);
        collector_free(&c);
    }
    ctx->agg_vals = NULL;
    return ok;
}

bool select_windowed(Select *s, const SourceList *sl, ResultCol *rcs, int ncols, int *ref, EvalCtx *ctx,
                            ExprList *wins, int64_t limit, int64_t offset, RowSink *sink) {
    int width = sl->n > 1 ? sl->width : 0;
    WinRows rows = {0};
    bool ok = true;
    size_t enough = SIZE_MAX;
    WinNeed need;
    if (window_need(s, sl, rcs, ref, wins, limit, offset, ctx->arena, &need)) {
        if (need.first > 0 && !need.nby) {
            enough = (size_t)need.first; /* (as the scan gives them) */
        } else {
            ok = need.first > 0 ? select_first_rows(s, sl, ctx, need.by, need.nby, need.first, &rows)
                                : window_first_of_each(s, sl, ctx, &need, &rows);
            if (ok) ok = window_finish(s, rcs, ncols, ref, ctx, wins, rows.items, rows.len, limit, offset, sink);
            vec_free(&rows);
            return ok;
        }
    }
    Scan sc;
    const WindowSpec *w = window_first(wins, NULL, NULL);
    scan_to_sort(&sc, s, sl, ctx, window_terms(w, ctx->arena), w->npart + w->norder);
    while (ok && rows.len < enough && scan_next(&sc, &ok)) {
        bool keep = true;
        if (!sc.exact) ok = scan_where_ok(&sc, ctx, s->where, &keep);
        if (!ok || !keep) continue;
        const Value *r = ctx->row;
        if (width && r) {
            Value *copy = arena_alloc_raw(ctx->arena, sizeof(Value) * (size_t)width);
            memcpy(copy, r, sizeof(Value) * (size_t)width);
            r = copy;
        }
        vec_push(&rows, ((WinRow){r, ctx->rowid, NULL}));
    }
    if (ok) ok = window_finish(s, rcs, ncols, ref, ctx, wins, rows.items, rows.len, limit, offset, sink);
    vec_free(&rows);
    return ok;
}
