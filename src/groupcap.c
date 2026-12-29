#include "groupcap.h"
#include "ast_copy.h"
#include "astwalk.h"
#include "btree.h"
#include "catrec.h"
#include "codec.h"
#include "cold.h"
#include "groupbest.h"
#include "nearcap.h"
#include "rowhold.h"
#include "vecscan.h"

#include <math.h>
#include <string.h>

enum { LARGE = ROWS_FROM(4096), FEW = 64, SAMPLE = 256, ALONE = 4, JOINED = ROWS_FROM(200000), SORTED = ROWS_FROM(40000) };

static bool nothing(RowSink *k, int ncols, const char *const *names) {
    (void)k, (void)ncols, (void)names;
    return true;
}

static uint64_t rows_of(const Table *t) { return t->origin ? t->origin->root_rows : table_cold(t) ? t->root_rows : table_rows(t); }

/* ---- does a column have few values? A look at some rows ---- */

typedef struct Seen {
    Arena a;
    Value v[FEW + 1];
    size_t n;
    int col;
    const Table *t;
} Seen;

static void see(Seen *s, Value v) {
    for (size_t i = 0; i < s->n; i++) {
        if (value_compare(s->v[i], v) == 0) return;
    }
    if (s->n <= FEW) s->v[s->n++] = v;
}

static bool see_row(void *ud, int64_t rowid, const uint8_t *data, uint32_t len) {
    (void)rowid;
    Seen *s = ud;
    Dec d = {data, data + len, true};
    for (int c = 0; c < s->col; c++) dec_skip(&d);
    see(s, stored_value(&d, &s->a, &s->t->cols[s->col]));
    return d.ok;
}

/* So many (FEW + 1: or more) are in a sample; 0: not to be told. */
static size_t values_seen(const Db *db, const Table *t, int col) {
    Seen s = {.col = col, .t = t};
    const Table *file = t->origin ? t->origin : table_cold(t) ? t : NULL;
    bool ok = true;
    arena_init(&s.a, 4096);
    if (file) {
        const uint64_t n = file->root_rows, some = n < SAMPLE ? n : SAMPLE;
        ok = bt_slice(db->pager, file->root, 0, some / 2, see_row, &s) && bt_slice(db->pager, file->root, n - some / 2, some / 2, see_row, &s);
    } else {
        const size_t n = t->rows.len, step = n / SAMPLE + 1;
        for (size_t i = 0; i < n && s.n <= FEW; i += step) see(&s, t->rows.items[i]->vals[col]);
    }
    arena_free(&s.a);
    return ok ? s.n : 0;
}

/* The column of a table of its own that key is: its place among the sources
 * (-1: none), *col. */
static int key_source(const Select *s, const SourceList *sl, const Expr *key, int *col) {
    if (key->kind != EX_COLUMN || key->depth || key->col < 0 || key->coll) return -1;
    const int k = access_src_of_col(sl, key->col);
    const Source *src = &sl->src[k];
    const FromItem *it = &s->from[k];
    const Table *t = src->t;
    *col = access_level_col(sl, k, key);
    return *col < 0 || *col >= t->ncols || *col == t->ipk || src->lateral || t->stream || t->gen || t->fts || t->auto_index || !it->name || it->sub || it->is_func || it->names ? -1 : k;
}

bool few_groups_there(const Select *s, const SourceList *sl, EvalCtx *ctx, const Expr *key, int64_t most) {
    int c;
    const int k = key_source(s, sl, key, &c);
    const size_t n = k >= 0 ? values_seen(ctx->db, sl->src[k].t, c) : 0;
    return n && n <= FEW && (int64_t)n <= most;
}

/* ---- its values, and how many rows the rarest has ---- */

static Expr *number(Arena *a, int64_t n) {
    Expr *e = arena_alloc(a, sizeof *e);
    *e = (Expr){.kind = EX_LITERAL, .lit = v_int(n)};
    return e;
}

/* SELECT col, count(*) FROM the table of source k WHERE own GROUP BY col */
static bool values_of(EvalCtx *ctx, const FromItem *item, const Table *t, int col, const Expr *own, RowHold *h) {
    Arena *a = ctx->arena;
    Select *q = select_alone(a, item, own ? ast_copy_expr(a, own, NULL, NULL) : NULL);
    Expr *c = arena_alloc(a, sizeof *c), *all = arena_alloc(a, sizeof *all), *by = arena_alloc(a, sizeof *by);
    *c = *by = (Expr){.kind = EX_COLUMN, .name = t->cols[col].name, .star = col + 1};
    *all = (Expr){.kind = EX_FUNC, .name = "count", .star_arg = true};
    q->cols = arena_alloc(a, sizeof *q->cols * 2);
    q->cols[0] = (ResultCol){c, NULL, "key"};
    q->cols[1] = (ResultCol){all, NULL, "n"};
    q->ncols = 2;
    q->group = arena_alloc(a, sizeof *q->group);
    q->group[0] = by;
    q->ngroup = 1;
    q->limit = number(a, FEW + 1);
    DbError scratch = {0};
    RowSink none = {.err = &scratch};
    row_hold(h, &none, a, 2);
    h->sink.begin = nothing;
    Db *db = ctx->db;
    const uint64_t colds = db->cold_uses;
    const bool ok = run_select(db, q, &h->sink, &scratch, NULL) && !scratch.set;
    cold_release(db, colds);
    return ok && h->rows.len && h->rows.len <= FEW;
}

/* ---- the nearest rows ---- */

/* The first `most` rows of s by score, with also in its WHERE: their key and score. */
static bool nearest_rows(Select *s, const SourceList *sl, EvalCtx *outside, const FewGroups *g, Expr *also, int64_t most, RowHold *h) {
    Arena *a = outside->arena;
    Select *q = arena_alloc(a, sizeof *q);
    ResultCol *rcs = arena_alloc(a, sizeof *rcs * 2);
    int *ref = arena_alloc(a, sizeof *ref);
    rcs[0] = (ResultCol){(Expr *)g->key, NULL, "key"};
    rcs[1] = (ResultCol){g->score, NULL, "score"};
    ref[0] = 1;
    *q = (Select){.from = s->from, .nfrom = s->nfrom, .where = best_also(a, s->where, also), .cols = rcs, .ncols = 2, .subs = s->subs, .order = arena_alloc(a, sizeof *q->order), .norder = 1};
    q->order[0] = (OrderTerm){.e = g->score, .desc = g->down, .nulls = g->nones ? 1 : 2};
    ReadySelect r = {.of = q, .sl = sl, .rcs = rcs, .ncols = 2, .ref = ref};
    EvalCtx ctx = *outside;
    ctx.sel = q;
    RowSink none = {.err = outside->err};
    row_hold(h, &none, a, 2);
    h->sink.begin = nothing;
    const bool ok = ready_rows(q, &r, &ctx, most, 0, &h->sink); /* (one farther than need be is a bound as well) */
    Scan sc;
    scan_init(&sc, sl, s->from, &ctx);
    cold_unfill(&sc);
    return ok;
}

typedef struct Reach {
    int64_t had[FEW]; /* per key: so many of the rows found, */
    double far;       /* … the score of the last one needed of all that had `each` */
    size_t full;      /* so many had */
} Reach;

static void reach(Reach *x, const RowHold *h, const RowHold *keys, int64_t each) {
    const size_t n = keys->rows.len;
    memset(x, 0, sizeof *x);
    for (size_t i = 0; i < h->rows.len && h->rows.items[i][1].type == VT_REAL && x->full < n; i++) {
        size_t k = 0;
        while (k < n && value_compare(keys->rows.items[k][0], h->rows.items[i][0]) != 0) k++;
        if (k == n || ++x->had[k] != each) continue;
        x->full++;
        x->far = h->rows.items[i][1].u.r;
    }
}

/* key = v */
static Expr *equal(Arena *a, const Expr *key, Value v) {
    Expr *e = arena_alloc(a, sizeof *e), *lit = arena_alloc(a, sizeof *lit);
    *lit = (Expr){.kind = EX_LITERAL, .lit = v, .konst = true, .bound = true, .off = key->off, .end = key->end};
    *e = (Expr){.kind = EX_BINARY, .op = OP_EQ, .a = (Expr *)key, .b = lit, .bound = true, .off = key->off, .end = key->end};
    return e;
}

/* score, no farther than that */
static Expr *cap_at(Arena *a, const FewGroups *g, double far) {
    Expr *num = arena_alloc(a, sizeof *num), *cap = arena_alloc(a, sizeof *cap);
    *num = (Expr){.kind = EX_LITERAL, .lit = v_real(far), .konst = true, .bound = true, .off = g->score->off, .end = g->score->end};
    *cap = (Expr){.kind = EX_BINARY, .op = g->down ? OP_GE : OP_LE, .a = g->score, .b = num, .bound = true, .off = g->score->off, .end = g->score->end};
    return cap;
}

/* The same for the one group there is, WHERE fixes the key: its first rows. */
static Expr *one_group_cap(Select *s, const SourceList *sl, EvalCtx *ctx, const FewGroups *g) {
    RowHold h;
    const bool ok = nearest_rows(s, sl, ctx, g, NULL, g->each, &h);
    const Value *last = ok && (int64_t)h.rows.len == g->each ? h.rows.items[g->each - 1] : NULL;
    Expr *cap = last && last[1].type == VT_REAL && h.rows.items[0][1].type == VT_REAL ? cap_at(ctx->arena, g, last[1].u.r) : NULL;
    row_hold_free(&h);
    return cap;
}

static bool of_rowid(const Expr *e, const SourceList *sl) {
    if (!e) return false;
    const int c = access_level_col(sl, 0, e);
    if (c >= 0 && (c == sl->src[0].t->ncols || c == sl->src[0].t->ipk)) return true;
    bool there = of_rowid(e->a, sl) || of_rowid(e->b, sl) || of_rowid(e->c, sl);
    for (int i = 0; i < e->nargs && !there; i++) there = of_rowid(e->args[i], sl);
    return there;
}

Expr *few_groups_cap(Select *s, const SourceList *sl, EvalCtx *ctx, FewGroups *g) {
    const Db *db = ctx->db;
    Arena *a = ctx->arena;
    const Expr *key = g->key;
    Expr *score = g->score;
    const bool down = g->down;
    const int64_t each = g->each;
    g->few = false;
    Score x;
    if (!score_of(ctx, score, &x) || x.in->kind != EX_FUNC || x.in->nargs != 2 || x.in->args[0]->konst == x.in->args[1]->konst) return NULL;
    int c = -1;
    const int k = key_source(s, sl, key, &c);
    if (k < 0 || ctx->parent || s->correlated || db->dry || db->plan || each < 1 || each > FEW) return NULL;
    const FromItem *it = &s->from[k];
    const Table *t = sl->src[k].t;
    uint64_t most_rows = 0;
    for (int i = 0; i < sl->n; i++) {
        if (i && s->from[i].join != JOIN_INNER && s->from[i].join != JOIN_CROSS) return NULL;
        const uint64_t n = rows_of(sl->src[i].t);
        if (s->where && near_capped(ctx, &sl->src[i], s->where)) return NULL;
        if (n > most_rows) most_rows = n;
    }
    bool cold = false;
    for (int i = 0; i < sl->n; i++) cold = cold || sl->src[i].t->origin || table_cold(sl->src[i].t);
    const bool pays = cold || sl->n == 1 || most_rows >= (g->sorts ? SORTED : JOINED); /* (a pass over the copies of a join's columns takes no longer for fewer) */
    if (!pays && g->most == INT64_MAX) return NULL;
    if (where_fixes(s->where, key->col)) {
        g->few = g->most > 0;
        return g->few && pays ? one_group_cap(s, sl, ctx, g) : NULL;
    }
    if (!few_groups_there(s, sl, ctx, key, g->most)) return NULL;
    if (s->where && expr_has_subquery(s->where) && !check_unrun(ctx, s->where)) return NULL; /* (bound: which of the terms are of one table?) */
    Scan sc;
    scan_init(&sc, sl, s->from, ctx);
    access_terms(&sc, s->where);
    /* (in the file each search would read again the rows that other conditions find, or all of a table) */
    RowHold keys, h;
    double kept = 1;
    for (int i = 0; cold && i < sl->n; i++) {
        const Expr *own = sl->n == 1 ? s->where : access_own_plain(&sc, i);
        const double share = own ? share_kept(ctx, &sl->src[i], own) : 1;
        if (rows_of(sl->src[i].t) == most_rows && !(share > 0.08)) return NULL;
        kept *= share;
    }
    /* (the values of a large table's column take a pass over it: rows of a range, or few of a join, are read as soon as counted) */
    if (cold && s->where && rows_of(t) > most_rows / 4 && !(kept > 0.6) && (sl->n > 1 || of_rowid(s->where, sl))) return NULL;
    double total = 0, least = INFINITY;
    bool ok = values_of(ctx, it, t, c, sl->n == 1 ? s->where : access_own_terms(&sc, k), &keys);
    ok = g->few = ok && (int64_t)keys.rows.len <= g->most;
    for (size_t i = 0; ok && i < keys.rows.len; i++) {
        const double n = (double)keys.rows.items[i][1].u.i;
        total += n;
        if (n < least) least = n;
    }
    /* (so many rows have, as a rule, some of each) */
    const double some = !ok ? INFINITY : ((double)each + log((double)keys.rows.len) + 2) * 2 * total / least + 16;
    ok = ok && pays && (sl->n == 1 || total * 8 >= (double)rows_of(t)); /* (else the join finds few rows by the group's table) */
    const uint64_t limit = most_rows / (uint64_t)(cold ? ROWS_FROM(256) : 64); /* (a search in the file finds no more: jointopk.c takes four times as many) */
    Expr *cap = NULL;
    if (ok && some <= (double)limit) {
        Reach to;
        ok = nearest_rows(s, sl, ctx, g, NULL, (int64_t)some, &h);
        reach(&to, &h, &keys, each);
        ok = ok && h.rows.len && h.rows.items[0][1].type == VT_REAL; /* (one without a distance comes first) */
        row_hold_free(&h);
        ok = ok && to.full + ALONE >= keys.rows.len;
        /* (the vector's neighbours are of other groups: a search in each of these) */
        for (size_t i = 0; ok && i < keys.rows.len; i++) {
            if (to.had[i] >= each) continue;
            const Value v = keys.rows.items[i][0];
            ok = v.type != VT_NULL && nearest_rows(s, sl, ctx, g, equal(a, key, v), each, &h);
            if (v.type == VT_NULL) break;
            const Value *last = h.rows.len == (size_t)each ? h.rows.items[each - 1] : NULL;
            ok = ok && last && last[1].type == VT_REAL && h.rows.items[0][1].type == VT_REAL;
            if (ok && (!to.full++ || (down ? last[1].u.r < to.far : last[1].u.r > to.far))) to.far = last[1].u.r;
            row_hold_free(&h);
        }
        if (ok) cap = cap_at(a, g, to.far);
    }
    row_hold_free(&keys);
    return cap;
}

const Expr *few_partitions(Select *s, const SourceList *sl, EvalCtx *ctx, const WinNeed *need) {
    if (need->npart != 1 || need->nby < 2 || need->ties) return s->where;
    const OrderTerm *o = &need->by[1];
    Score x;
    if (!score_of(ctx, o->e, &x) || x.agg || x.down != o->desc || !distance_of_large(sl, x.in)) return s->where;
    /* (else the first rows of all partitions together are found sooner) */
    const int64_t most = window_leads(s, ctx, need) ? (s->rn_lead - 1) / need->each : INT64_MAX;
    FewGroups g = {.key = need->by[0].e, .score = o->e, .down = o->desc, .nones = o->nulls ? o->nulls == 1 : !o->desc, .each = need->each, .most = most, .sorts = true};
    Expr *cap = few_groups_cap(s, sl, ctx, &g);
    return cap ? best_also(ctx->arena, s->where, cap) : s->where;
}
