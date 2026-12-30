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
#include "firstparts.h"
#include "groupcap.h"
#include "select_int.h"
#include "winkeys.h"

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
bool window_same(const Expr *a, const Expr *b) {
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

/* seq: which call is computed when, again: in the order that the one before it
 * has; wins->len: none, only the order of the first one's window. Returns
 * how many steps, at most one more than calls. */
static size_t window_steps(const ExprList *wins, const WindowSpec **firsts, size_t *seq, bool *again) {
    size_t n = 0;
    const WindowSpec *first = NULL;
    bool named = false, others = false;
    for (size_t i = 0; i < wins->len; i++) {
        if (window_same(wins->items[i], wins->items[0])) named |= wins->items[i]->win_named;
        else others = true;
    }
    /* ORDER BY 2, a call with the window of the first one, among other windows:
     * what it sorts by, and shows, is computed before all others then */
    const bool early = named && others;
    if (early) first = wins->items[0]->win;
    for (size_t i = 0; i < wins->len && early && seq; i++) {
        if (!wins->items[i]->win_named || !window_same(wins->items[i], wins->items[0])) continue;
        again[n] = n > 0;
        seq[n++] = i;
    }
    for (size_t w = wins->len; w-- > 0;) {
        const WindowSpec *win = wins->items[w]->win;
        bool known = false;
        for (size_t i = 0; i < w && !known; i++) known = window_same(wins->items[i], wins->items[w]);
        if (known) continue;
        if (!first) first = win;
        bool more = false;
        for (size_t i = w; seq && i < wins->len; i++) {
            if ((i > w && !window_same(wins->items[i], wins->items[w])) || (early && !w && wins->items[i]->win_named)) continue;
            again[n] = more;
            seq[n++] = i;
            more = true;
        }
        if (seq && !more) again[n] = false, seq[n++] = wins->len;
    }
    *firsts = first;
    return n;
}

const WindowSpec *window_first(const ExprList *wins) {
    const WindowSpec *first;
    window_steps(wins, &first, NULL, NULL);
    return first;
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

/* The rows of a window in its order, and where its functions' values go. */
typedef struct WinRun {
    EvalCtx *ctx;
    const WindowSpec *win;
    const Expr *call;
    const WinRow *rows;
    const uint32_t *idx; /* the rows in order */
    const uint8_t *edge; /* where partitions and equal rows start (winkeys.h) */
    const Value *by;     /* per row: RANGE n PRECEDING goes by it */
    const Value *arg;    /* per row the first argument, if it is a plain column (else NULL) */
    Value *out;          /* … of the function: for the row at j or, */
    size_t step;         /* by_row, for row idx[j] at so many times that */
    bool by_row;
} WinRun;

static Value *out_at(const WinRun *w, size_t j) { return &w->out[(w->by_row ? w->idx[j] : j) * w->step]; }

static const WinRow *row_at(const WinRun *w, size_t j) { return &w->rows[w->idx[j]]; }

/* The first argument's value for the j-th row. */
static bool arg_at(const WinRun *w, size_t j, Value *v) {
    if (w->arg) {
        *v = w->arg[w->idx[j]];
        return true;
    }
    win_set(w->ctx, row_at(w, j));
    return eval_expr(w->ctx, w->call->args[0], v);
}

static size_t next_edge(const WinRun *w, size_t j, uint8_t what) {
    j++;
    while (!(w->edge[j] & what)) j++;
    return j;
}

/* n of nth_value(x, n) for the current row. */
static bool nth_of(EvalCtx *ctx, const Expr *call, int64_t *n) {
    Value v;
    if (!eval_expr(ctx, call->args[1], &v)) return false;
    v = value_to_numeric(v);
    *n = v.type == VT_INT ? v.u.i : v.type == VT_REAL && v.u.r == (double)(int64_t)v.u.r ? (int64_t)v.u.r : 0;
    if (*n > 0) return true;
    db_error(ctx->err, "syntax_error", call->off, "second argument to nth_value must be a positive integer");
    db_error_hint(ctx->err, "nth_value(x, n) reads the n-th row of the frame; n must be 1 or more");
    return false;
}

/* lag, lead, first/last/nth_value for the partition [ps, pe): the value of
 * another row (frame: the partition's start to the last equal row, SQLite's
 * default). */
static bool values_of_others(const WinRun *w, int kind, size_t ps, size_t pe) {
    EvalCtx *ctx = w->ctx;
    const Expr *call = w->call;
    const bool shifts = kind == WK_LAG || kind == WK_LEAD, fixed = !shifts || call->nargs < 2 || call->args[1]->konst;
    int64_t off = 1;
    bool known = true, first = true;
    size_t peer_end = ps;
    for (size_t j = ps; j < pe; j++) {
        int64_t at = -1; /* the row to read; -1: none */
        if (j == peer_end) peer_end = next_edge(w, j, WE_PEERS);
        if (shifts) {
            if (!fixed || first) {
                bool ok = true;
                win_set(ctx, row_at(w, j));
                known = win_offset(ctx, call, &off, &ok);
                if (!ok) return false;
                first = false;
            }
            const int64_t t = (int64_t)j + (kind == WK_LAG ? -off : off);
            if (known && t >= (int64_t)ps && t < (int64_t)pe) {
                at = t;
            } else if (known && call->nargs > 2) {
                win_set(ctx, row_at(w, j));
                if (!eval_expr(ctx, call->args[2], out_at(w, j))) return false;
                continue;
            }
        } else if (kind == WK_NTH_VALUE) {
            int64_t n;
            win_set(ctx, row_at(w, j));
            if (!nth_of(ctx, call, &n)) return false;
            if (n <= (int64_t)(peer_end - ps)) at = (int64_t)ps + n - 1;
        } else {
            at = kind == WK_FIRST_VALUE ? (int64_t)ps : (int64_t)peer_end - 1;
        }
        if (at < 0) *out_at(w, j) = v_null();
        else if (!arg_at(w, (size_t)at, out_at(w, j))) return false;
    }
    return true;
}

/* ---- frames ---- */

/* Value of a RANGE bound: the first (lo) or one past the last row of the
 * partition [ps, pe) whose key is within off of row j's (the single
 * ORDER BY term; keys that are not numbers only reach their equals,
 * [gs, ge)). The rows are sorted by it. */
static size_t range_edge(const WinRun *w, size_t ps, size_t pe, size_t j, const OrderTerm *ot, double off, bool lo, bool preceding, size_t gs, size_t ge) {
    bool desc = ot->desc;
    bool nulls_first = ot->nulls ? ot->nulls == 1 : !desc;
    Value kj = w->by[w->idx[j]];
    if (kj.type != VT_INT && kj.type != VT_REAL) return lo ? gs : ge;
    double c = kj.type == VT_INT ? (double)kj.u.i : kj.u.r;
    /* the bound's value: earlier rows (PRECEDING) are smaller ascending */
    double bound = (preceding != desc) ? c - off : c + off;
    while (ps < pe) {
        const size_t x = ps + (pe - ps) / 2;
        Value v = w->by[w->idx[x]];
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

/* The frames of the partition [ps, pe): row ps + i's frame is
 * [fs[i], fe[i]), its equals [gs[i], ge[i]).
 * SQLite's default without a frame clause: the partition up to the row's
 * last equal (all of it without ORDER BY). False on a bad offset. */
typedef struct Frames {
    size_t *fs, *fe, *gs, *ge;
    bool grows; /* every frame starts at ps and the ends do not go back */
    bool moves; /* neither the starts nor the ends go back */
} Frames;

static bool frame_bounds(const WinRun *w, size_t ps, size_t pe, Frames *f) {
    EvalCtx *ctx = w->ctx;
    const WindowSpec *win = w->win;
    Arena *a = ctx->arena;
    size_t n = pe - ps;
    f->fs = arena_alloc_raw(a, sizeof(size_t) * (n + 1));
    f->fe = arena_alloc_raw(a, sizeof(size_t) * (n + 1));
    f->gs = arena_alloc_raw(a, sizeof(size_t) * (n + 1));
    f->ge = arena_alloc_raw(a, sizeof(size_t) * (n + 1));
    size_t *gfirst = arena_alloc_raw(a, sizeof(size_t) * (n + 2)), *gi = arena_alloc_raw(a, sizeof(size_t) * (n + 1));
    size_t ng = 0;
    for (size_t j = ps; j < pe;) {
        const size_t e = next_edge(w, j, WE_PEERS);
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
            else fs = range_edge(w, ps, pe, j, ot, so, true, true, f->gs[i], f->ge[i]);
            break;
        default: /* FOLLOWING */
            if (frame == FR_ROWS) fs = (double)(pe - j) > so ? j + (size_t)so : pe;
            else if (frame == FR_GROUPS) fs = (double)(ng - (size_t)g) > so ? gfirst[g + (int64_t)so] : pe;
            else fs = range_edge(w, ps, pe, j, ot, so, true, false, f->gs[i], f->ge[i]);
            break;
        }
        switch (fend) { /* one past the last row */
        case FB_UNBOUNDED_FOLLOWING: fe = pe; break;
        case FB_CURRENT: fe = frame == FR_ROWS ? j + 1 : f->ge[i]; break;
        case FB_FOLLOWING:
            if (frame == FR_ROWS) fe = (double)(pe - j - 1) > eo ? j + 1 + (size_t)eo : pe;
            else if (frame == FR_GROUPS) fe = (double)(ng - 1 - (size_t)g) > eo ? gfirst[g + (int64_t)eo + 1] : pe;
            else fe = range_edge(w, ps, pe, j, ot, eo, false, false, f->gs[i], f->ge[i]);
            break;
        default: /* PRECEDING */
            if (frame == FR_ROWS) fe = (double)(j - ps) >= eo ? j + 1 - (size_t)eo : ps;
            else if (frame == FR_GROUPS) fe = (double)g >= eo ? gfirst[g - (int64_t)eo + 1] : ps;
            else fe = range_edge(w, ps, pe, j, ot, eo, false, true, f->gs[i], f->ge[i]);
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
static bool win_moving_best(const WinRun *w, bool max, size_t ps, size_t pe, const Frames *f) {
    Arena *a = w->ctx->arena;
    const int coll = expr_collation(w->call->args[0]);
    Value *v = arena_alloc_raw(a, sizeof *v * (pe - ps + 1));
    size_t *q = arena_alloc_raw(a, sizeof *q * (pe - ps + 1)), head = 0, tail = 0, added = ps;
    for (size_t j = ps; j < pe; j++) {
        const size_t i = j - ps;
        for (; added < f->fe[i]; added++) {
            Value *x = &v[added - ps];
            if (!arg_at(w, added, x)) return false;
            if (x->type == VT_NULL) continue;
            while (tail > head) {
                const int c = value_compare_coll(v[q[tail - 1] - ps], *x, coll);
                if (max ? c > 0 : c < 0) break;
                tail--;
            }
            q[tail++] = added;
        }
        while (head < tail && q[head] < f->fs[i]) head++;
        *out_at(w, j) = head < tail && f->fs[i] < f->fe[i] ? v[q[head] - ps] : v_null();
    }
    return true;
}

static bool step(const WinRun *w, AggState *st, AggKind kind, size_t j) {
    if (w->arg) return agg_step_value(st, kind, w->call, w->ctx, w->arg[w->idx[j]]);
    if (kind == AGG_COUNT_STAR) return st->count++, true;
    win_set(w->ctx, row_at(w, j));
    return agg_step(st, kind, w->call, w->ctx);
}

/* The aggregate as it stands, for the rows [from, to). */
static bool give(const WinRun *w, AggState *st, AggKind kind, size_t from, size_t to) {
    Value v;
    win_set(w->ctx, row_at(w, from));
    if (!agg_final(st, kind, w->call, w->ctx, &v)) return false;
    if (v.type == VT_TEXT || v.type == VT_BLOB) v = value_copy(w->ctx->arena, v); /* (the buffer grows on) */
    for (size_t j = from; j < to; j++) *out_at(w, j) = v;
    return true;
}

/* An aggregate OVER (…) for the partition [ps, pe). Frames that all start
 * at the partition's start grow one aggregate; where they move on, the
 * rows left behind are taken out of it again if that can be done; others
 * are computed per row. */
static bool win_aggregate(const WinRun *w, AggKind kind, size_t ps, size_t pe) {
    const WindowSpec *win = w->win;
    AggState st;
    memset(&st, 0, sizeof st);
    if (!w->call->nagg_order && win->exclude == FX_NO_OTHERS && (!win->frame || (win->fstart == FB_UNBOUNDED_PRECEDING && (win->fend == FB_CURRENT || win->fend == FB_UNBOUNDED_FOLLOWING)))) {
        const bool all = win->frame && win->fend == FB_UNBOUNDED_FOLLOWING, each = win->frame == FR_ROWS;
        for (size_t j = ps, e; j < pe; j = e) {
            e = all ? pe : each ? j + 1 : next_edge(w, j, WE_PEERS);
            for (size_t x = j; x < e; x++) {
                if (!step(w, &st, kind, x)) return false;
            }
            if (!give(w, &st, kind, j, e)) return false;
        }
        return true;
    }
    Frames f;
    if (!frame_bounds(w, ps, pe, &f)) return false;
    const bool grows = f.grows && win->exclude == FX_NO_OTHERS && !w->call->nagg_order;
    const bool moves = !grows && f.moves && win->exclude == FX_NO_OTHERS;
    if (moves && (kind == AGG_MIN || kind == AGG_MAX)) return win_moving_best(w, kind == AGG_MAX, ps, pe, &f);
    const bool back = moves && agg_unsteps(kind, w->call);
    size_t added = ps, out = ps;
    for (size_t j = ps; j < pe; j++) {
        size_t i = j - ps;
        if (back) {
            for (; out < f.fs[i] && out < added; out++) {
                win_set(w->ctx, row_at(w, out));
                if (!agg_unstep(&st, kind, w->call, w->ctx)) return false;
            }
            for (; out < f.fs[i] && win->fstart == FB_FOLLOWING && win->frame != FR_ROWS; out++, added++) { /* (as in SQLite 3.55: rows before 1 FOLLOWING come and go, but for ROWS) */
                if (!step(w, &st, kind, out)) return false;
                win_set(w->ctx, row_at(w, out));
                if (!agg_unstep(&st, kind, w->call, w->ctx)) return false;
            }
            if (out < f.fs[i]) out = added = f.fs[i]; /* (rows that no frame has: 1 PRECEDING AND 3 PRECEDING) */
        } else if (!grows) {
            memset(&st, 0, sizeof st);
            added = f.fs[i];
        }
        for (; added < f.fe[i]; added++) {
            if (!grows && frame_excluded(win, &f, ps, added, j)) continue;
            if (!step(w, &st, kind, added)) return false;
        }
        if (!give(w, &st, kind, j, j + 1)) return false;
    }
    return true;
}

/* first_value / last_value / nth_value with an explicit frame: the
 * frame's first, last or n-th row (EXCLUDE leaves rows out). */
static bool win_framed_value(const WinRun *w, int kind, size_t ps, size_t pe) {
    Frames f;
    if (!frame_bounds(w, ps, pe, &f)) return false;
    for (size_t j = ps; j < pe; j++) {
        size_t i = j - ps;
        int64_t want = 1, at = -1;
        win_set(w->ctx, row_at(w, j));
        if (kind == WK_NTH_VALUE && !nth_of(w->ctx, w->call, &want)) return false;
        if (kind == WK_LAST_VALUE) {
            for (size_t x = f.fe[i]; x-- > f.fs[i] && at < 0;) {
                if (!frame_excluded(w->win, &f, ps, x, j)) at = (int64_t)x;
            }
        } else {
            int64_t seen = 0;
            for (size_t x = f.fs[i]; x < f.fe[i] && at < 0; x++) {
                if (!frame_excluded(w->win, &f, ps, x, j) && ++seen == want) at = (int64_t)x;
            }
        }
        if (at < 0) *out_at(w, j) = v_null();
        else if (!arg_at(w, (size_t)at, out_at(w, j))) return false;
    }
    return true;
}

/* ---- numbers ---- */

static bool tiles_of(const WinRun *w, size_t ps, int64_t *tiles) {
    Value t;
    win_set(w->ctx, row_at(w, ps));
    if (!eval_expr(w->ctx, w->call->args[0], &t)) return false;
    t = value_to_numeric(t);
    *tiles = t.type == VT_INT ? t.u.i : t.type == VT_REAL ? (int64_t)t.u.r : 0;
    if (*tiles > 0) return true;
    db_error(w->ctx->err, "syntax_error", w->call->off, "argument of ntile must be a positive integer");
    db_error_hint(w->ctx->err, "ntile(n) splits each partition into n groups; n must be 1 or more");
    return false;
}

/* The group of row (from 0) of total, as SQLite's ntile: the first
 * total % tiles groups get one row more. */
static int64_t tile(int64_t row, int64_t total, int64_t tiles) {
    const int64_t size = total / tiles;
    if (size == 0) return row + 1;
    const int64_t large = total - tiles * size, small_from = large * (size + 1);
    return row < small_from ? 1 + row / (size + 1) : 1 + large + (row - small_from) / size;
}

/* row_number … ntile for the partition [ps, pe). */
static bool numbers(const WinRun *w, int kind, size_t ps, size_t pe) {
    const int64_t total = (int64_t)(pe - ps);
    int64_t tiles = 1, dense = 0;
    if (kind == WK_NTILE && !tiles_of(w, ps, &tiles)) return false;
    if (kind == WK_ROW_NUMBER || kind == WK_NTILE) {
        for (size_t j = ps; j < pe; j++) *out_at(w, j) = v_int(kind == WK_NTILE ? tile((int64_t)(j - ps), total, tiles) : (int64_t)(j - ps) + 1);
        return true;
    }
    for (size_t j = ps, e; j < pe; j = e) {
        e = next_edge(w, j, WE_PEERS);
        dense++;
        const int64_t before = (int64_t)(j - ps);
        const Value v = kind == WK_RANK         ? v_int(before + 1)
                        : kind == WK_DENSE_RANK ? v_int(dense)
                        : kind == WK_CUME_DIST  ? v_real((double)(e - ps) / (double)total)
                                                : v_real(total > 1 ? (double)before / (double)(total - 1) : 0.0);
        for (size_t x = j; x < e; x++) *out_at(w, x) = v;
    }
    return true;
}

/* A window function for all rows. */
static bool win_function(const WinRun *w, size_t n) {
    const int kind = window_kind(w->call);
    const AggKind agg = kind == WK_AGG ? aggregate_kind(w->call) : AGG_NONE;
    for (size_t ps = 0, pe; ps < n; ps = pe) {
        pe = next_edge(w, ps, WE_PART);
        const bool framed = w->win->frame && (kind == WK_FIRST_VALUE || kind == WK_LAST_VALUE || kind == WK_NTH_VALUE);
        if (!(agg ? win_aggregate(w, agg, ps, pe) : kind < WK_LAG ? numbers(w, kind, ps, pe) : framed ? win_framed_value(w, kind, ps, pe) : values_of_others(w, kind, ps, pe))) return false;
    }
    return true;
}

/* Is its first argument asked for once per row or more (so that it is worth
 * having them in one place)? */
static bool reads_argument(const Expr *call, int kind) {
    return call->nargs > 0 && !call->agg_filter && !call->nagg_order && !call->distinct &&
           (kind == WK_AGG ? call->nargs == 1 && aggregate_kind(call) != AGG_COUNT_STAR : kind >= WK_LAG);
}

/* Computes the window values of n rows and sends the rows through the
 * collector (ORDER BY, DISTINCT, LIMIT) to sink. */
bool window_finish(Select *s, ResultCol *rcs, int ncols, int *ref, EvalCtx *ctx, ExprList *wins,
                          const WinRow *rows, size_t n, int64_t limit, int64_t offset, RowSink *sink) {
    enum { AHEAD = 8 };
    Arena *a = ctx->arena;
    bool ok = true;
    const size_t nw = wins->len;
    Value *vals = arena_alloc_raw(a, sizeof(Value) * (n * nw + 1));
    uint32_t *start = arena_alloc_raw(a, sizeof *start * (n + 1));
    for (size_t r = 0; r < n; r++) start[r] = (uint32_t)r;
    size_t *seq = arena_alloc_raw(a, sizeof(size_t) * (nw + 1));
    bool *again = arena_alloc_raw(a, sizeof(bool) * (nw + 1)), one = true;
    const WindowSpec *first;
    const size_t nstep = window_steps(wins, &first, seq, again);
    for (size_t q = 1; q < nstep; q++) one = one && again[q]; /* (one order: the values lie in it, too) */
    WinOrder o = {.idx = start};
    for (size_t q = 0; ok && q < nstep; q++) {
        const Expr *call = wins->items[seq[q] < nw ? seq[q] : 0];
        const WindowSpec *win = call->win;
        if (!again[q] && !win_order(ctx, win, window_terms(win, a), rows, n, o.idx, &o)) ok = false;
        if (!ok || !n) break;
        if (seq[q] == nw) continue;
        const WinRun w = {.ctx = ctx, .win = win, .call = call, .rows = rows, .idx = o.idx, .edge = o.edge, .by = o.by,
                          .arg = reads_argument(call, window_kind(call)) ? win_column(ctx, call->args[0], rows, n) : NULL,
                          .out = vals + seq[q], .step = nw, .by_row = !one};
        ok = win_function(&w, n);
    }
    if (ok) {
        Collector c;
        collector_init(&c, s, rcs, ncols, ref, ctx, limit, offset);
        for (size_t i = 0; ok && i < n; i++) {
            const size_t r = o.idx[i];
            if (i + AHEAD < n && rows[o.idx[i + AHEAD]].row) __builtin_prefetch(rows[o.idx[i + AHEAD]].row);
            win_set(ctx, &rows[r]);
            ctx->win_vals = vals + (one ? i : r) * nw;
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

static bool windowed(Select *s, const SourceList *sl, ResultCol *rcs, int ncols, int *ref, EvalCtx *ctx,
                     ExprList *wins, int64_t limit, int64_t offset, RowSink *sink) {
    int width = sl->n > 1 ? sl->width : 0;
    WinRows rows = {0};
    bool ok = true;
    size_t enough = SIZE_MAX;
    WinNeed need;
    const bool part = window_need(s, sl, rcs, ref, wins, limit, offset, ctx->arena, &need);
    if (sl->n > 1 && star_likely(sl) && reads_large(sl) && !(part && window_leads(s, ctx, &need))) { /* (else the first rows of all may do) */
        Scan of;
        scan_init(&of, sl, s->from, ctx);
        of.sorts = true;
        access_plan_order(&of, s->where);
        struct Star *star = star_begin(&of, s, rcs, ncols, ref, wins);
        if (star) return select_windowed(star->s, &star->sl, star->rcs, ncols, ref, &star->ctx, &star->wins, limit, offset, sink);
        if (of.failed) return false;
    }
    if (part) {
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
    const WindowSpec *w = window_first(wins);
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

bool select_windowed(Select *s, const SourceList *sl, ResultCol *rcs, int ncols, int *ref, EvalCtx *ctx,
                     ExprList *wins, int64_t limit, int64_t offset, RowSink *sink) {
    Expr *const where = s->where;
    WinNeed need;
    if (window_need(s, sl, rcs, ref, wins, limit, offset, ctx->arena, &need) && need.first <= 0) s->where = (Expr *)few_partitions(s, sl, ctx, &need);
    if (s->where == where) s->where = (Expr *)first_partitions(s, sl, rcs, ref, ctx, wins, limit, offset);
    const bool ok = windowed(s, sl, rcs, ncols, ref, ctx, wins, limit, offset, sink);
    s->where = where;
    return ok;
}
