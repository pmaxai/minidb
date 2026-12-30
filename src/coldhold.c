#include "coldhold.h"
#include "cold.h"
#include "cold_cover.h"
#include "cold_int.h"
#include "keymap.h"
#include "nearcap.h"
#include "select_int.h"

#include <string.h>

enum { LEAST = 48, MOST = 1 << 16, SHARE = 16, /* rows around; a 16th of the table's at most */
       MOST_TABLES = 8 };

typedef struct ColdHold {
    bool off;            /* not this way */
    Expr out;            /* the column of the query around that a column of the subquery is equal to */
    const Source *from;  /* … whose rows these are */
    size_t runs, enough; /* so many runs one by one, before it is worth it */
    SubHeap heap;        /* the keys whose rows are held */
    unsigned held;       /* tables of the subquery whose rows are held (bits) */
} ColdHold;

/* Values of both that are equal are the same: no conversion, no collation. */
static bool same_kind(const Expr *a, const Expr *b) {
    return !expr_collation(a) && !expr_collation(b) && ((a->aff >= AFF_NUMERIC && b->aff >= AFF_NUMERIC) || (a->aff == AFF_TEXT && b->aff == AFF_TEXT));
}

/* The stored tables of a subquery's FROM (NULL: something else), its columns
 * side by side, each table's with one more for the rowid. */
typedef struct Parts {
    const Table *t[MOST_TABLES];
    int base[MOST_TABLES], n;
} Parts;

static bool parts_of(const EvalCtx *ctx, const Select *sub, Parts *p) {
    *p = (Parts){.n = sub->nfrom};
    if (sub->nfrom < 1 || sub->nfrom > MOST_TABLES) return false;
    for (int k = 0, at = 0; k < p->n; k++) {
        const JoinKind how = sub->from[k].join;
        p->t[k] = sub_table(ctx, sub, k);
        if (!p->t[k] || how == JOIN_RIGHT || how == JOIN_FULL || sub->from[k].kept) return false;
        p->base[k] = at;
        at += p->t[k]->ncols + 1;
    }
    return true;
}

/* Which of them e, a column of the subquery, is of; *c: its number there. */
static int part_of(const Parts *p, const Expr *e, int *c) {
    for (int k = p->n; k-- > 0;) {
        if (e->col >= 0 && e->col < p->base[k]) continue;
        *c = e->col < 0 ? p->t[k]->ncols : e->col - p->base[k];
        return e->col < 0 && p->n > 1 ? -1 : k;
    }
    return -1;
}

static bool finds(const Table *t, int c) {
    if (c == t->ipk || c == t->ncols) return true;
    for (size_t i = 0; i < t->keys.len + t->indexes.len; i++) {
        const TableKey *k = i < t->keys.len ? &t->keys.items[i] : &t->indexes.items[i - t->keys.len];
        if (k->cols[0] == c) return true;
    }
    return false;
}

static bool in_file(const Table *t) { return table_cold(t) && !t->part && t->root_rows >= LARGE_TABLE_ROWS; }

/* A column of a table in the file, by which an index finds rows, that is equal
 * to `by`: a column of the query around (from -1), or of table `from`. */
typedef struct Link {
    int k, col, from, from_col;
    const Expr *in, *by;
} Link;

/* Such a term of w that says something of a table whose rows are not held yet
 * (bits); only: -1, or of this one alone. */
static bool link_of(const Parts *p, const Expr *w, unsigned held, int only, Link *l) {
    if (!w || w->kind != EX_BINARY) return false;
    if (w->op == OP_AND) return link_of(p, w->a, held, only, l) || link_of(p, w->b, held, only, l);
    if (w->op != OP_EQ || w->coll || w->rown || w->a->kind != EX_COLUMN || w->b->kind != EX_COLUMN || !same_kind(w->a, w->b)) return false;
    for (int side = 0; side < 2; side++) {
        const Expr *in = side ? w->b : w->a, *by = side ? w->a : w->b;
        if (in->depth || by->depth > 1) continue;
        const int k = part_of(p, in, &l->col);
        if (k < 0 || held >> k & 1 || (only >= 0 && k != only) || !in_file(p->t[k]) || !finds(p->t[k], l->col)) continue;
        l->from_col = 0;
        const int from = by->depth ? -1 : part_of(p, by, &l->from_col);
        if (by->depth ? held != 0 : from < 0 || !(held >> from & 1)) continue;
        *l = (Link){k, l->col, from, l->from_col, in, by};
        return true;
    }
    return false;
}

/* … of WHERE, or of a table's ON. */
static bool next_link(const Parts *p, const Select *sub, unsigned held, Link *l) {
    if (link_of(p, sub->where, held, -1, l)) return true;
    for (int k = 1; k < p->n; k++) {
        if (link_of(p, sub->from[k].on, held, sub->from[k].join == JOIN_LEFT ? k : -1, l)) return true;
    }
    return false;
}

/* How many terms of w hold subqueries. */
static int subs_in(const Expr *w) {
    if (w && w->kind == EX_BINARY && w->op == OP_AND) return subs_in(w->a) + subs_in(w->b);
    return cold_plain(w) ? 0 : 1;
}

/* Has sub a table whose rows for some keys can be read at once? */
static const Table *table_by_key(const EvalCtx *ctx, const Select *sub, ColdHold *h) {
    const Db *db = ctx->db;
    Parts p;
    Link l;
    if (!db->memo || db->dry || db->plan || ctx->parent || !ctx->scope || (ctx->sel && ctx->sel->ngroup) || sub->compound || sub->next || sub->nctes || !parts_of(ctx, sub, &p) || !next_link(&p, sub, 0, &l)) return NULL;
    h->out = *l.by;
    h->out.depth = 0;
    return p.t[l.k];
}

/* Are the rows of the stand-in `of` about as many as LIMIT wants (chosen for it)? */
static bool for_limit(const Select *s, const Table *of) {
    if (!of->origin || s->limit->kind != EX_LITERAL || s->limit->lit.type != VT_INT) return false;
    return s->limit->lit.u.i > 0 && of->rows.len / 2 <= (uint64_t)s->limit->lit.u.i;
}

/* EXISTS (SELECT … FROM t WHERE t.c = outer) for n rows: all values that c has are found by
 * a look at an index's data alone (subquery.c exists_plan), sooner than these rows. */
static bool values_do(const EvalCtx *ctx, const Select *sub, const Table *t, size_t n) {
    enum { PER_ROW = 128 };
    SubKey k;
    return sub->no_values && n > t->root_rows / PER_ROW && sub->nfrom == 1 && sub_key(ctx, sub, &k) && !k.rest && k.in->col >= 0 && cold_cover_ready(ctx->db, t, k.in->col);
}

static ColdHold *plan(const EvalCtx *ctx, const Select *sub) {
    ColdHold *h = arena_alloc(eval_kept(ctx), sizeof *h);
    const SourceList *sl = ctx->scope;
    const Select *s = ctx->sel;
    h->off = true;
    const Table *t = table_by_key(ctx, sub, h);
    if (!t) return h;
    const int k = sl->n == 1 ? 0 : access_src_of_col(sl, h->out.col);
    if (k < 0) return h;
    h->from = &sl->src[k];
    const Table *of = h->from->t;
    const size_t n = of->rows.len;
    if (of->stream || of->gen || of->fts || (of->origin && !of->cold_work) || n < LEAST || n > MOST || n > t->root_rows / SHARE || values_do(ctx, sub, t, n)) return h;
    h->off = false;
    const bool all = !s ? of->origin != NULL : sl->n == 1 && (!s->limit || for_limit(s, of)) && subs_in(s->where) < 2; /* (none: the rows of an UPDATE) */
    h->enough = all ? 1 : n / 4;
    return h;
}

/* A long list in e, which is tried value by value for each row here. */
static bool long_list(const Expr *e) {
    enum { MANY = 16 };
    if (!e) return false;
    if (e->kind == EX_IN && e->nargs > MANY) return true;
    return long_list(e->a) || long_list(e->b) || long_list(e->c);
}

static Expr *literal(Arena *a, Value v) {
    Expr *e = arena_alloc(a, sizeof *e);
    *e = (Expr){.kind = EX_LITERAL, .lit = v, .konst = true};
    return e;
}

/* The n keys are integers close together: `in BETWEEN the least AND the
 * greatest`, whose rows are found at once (some more do no harm); NULL: they are not. */
static Expr *keys_range(Arena *a, Expr *in, Expr *const *key, int n) {
    int64_t least = INT64_MAX, most = INT64_MIN;
    for (int i = 0; i < n; i++) {
        if (key[i]->lit.type != VT_INT) return NULL;
        const int64_t k = key[i]->lit.u.i;
        least = k < least ? k : least;
        most = k > most ? k : most;
    }
    if (!n || (uint64_t)most - (uint64_t)least > (uint64_t)n * 2) return NULL;
    Expr *e = arena_alloc(a, sizeof *e);
    *e = (Expr){.kind = EX_BETWEEN, .a = in, .b = literal(a, v_int(least)), .c = literal(a, v_int(most))};
    return e;
}

/* `column c of a table = one of the values of these keys`; NULL: they are too many for t. */
static Expr *keys_term(Arena *a, const Expr *in, int c, Expr **key, int n, const Table *t) {
    if ((size_t)n > t->root_rows / SHARE) return NULL;
    Expr *e = arena_alloc(a, sizeof *e), *col = arena_alloc(a, sizeof *col);
    *col = *in;
    col->col = c;
    Expr *range = keys_range(a, col, key, n);
    if (range) return range;
    *e = (Expr){.kind = EX_IN, .a = col, .args = key, .nargs = n};
    e->in = arena_alloc(a, sizeof *e->in);
    return e;
}

/* v, if it is one more key. */
static void add_key(Arena *a, KeyMap *m, Value v, Expr **key, int *n) {
    bool fresh;
    if (v.type == VT_NULL) return;
    keymap_add(m, &v, 1, &fresh);
    if (fresh) key[(*n)++] = literal(a, v);
}

static Value column_at(const Table *t, const Row *r, int c) { return c == t->ncols || c == t->ipk ? v_int(r->rowid) : r->vals[c]; }

/* The values of h->out among the rows around (heap.keys); false: not to be told. */
static bool outer_keys(const EvalCtx *outside, ColdHold *h, Expr **key, int *n) {
    Arena *a = outside->arena;
    const Table *of = h->from->t;
    const int c = h->out.col < 0 ? of->ncols : h->out.col - h->from->base;
    EvalCtx ctx = *outside;
    /* (the rows of a stand-in are those that WHERE let through) */
    Expr *own = ((const SourceList *)outside->scope)->n == 1 && !of->origin && outside->sel && outside->sel->where ? where_plain_terms(a, outside->sel->where) : NULL;
    if (long_list(own) || c < 0 || c > of->ncols) return false;
    for (size_t i = 0; i < of->rows.len; i++) {
        const Row *r = of->rows.items[i];
        Value v;
        ctx.row = r->vals;
        ctx.rowid = r->rowid;
        if (!own || (eval_quiet(&ctx, own, &v) && value_truth(v) == 1)) add_key(a, &h->heap.keys, column_at(of, r, c), key, n);
    }
    return true;
}

/* Which columns of table k the subquery reads. */
static const bool *columns_read(const EvalCtx *ctx, const Select *sub, const Parts *p, int k) {
    const int width = p->base[p->n - 1] + p->t[p->n - 1]->ncols + 1;
    Source *src = arena_alloc(ctx->arena, sizeof *src * (size_t)p->n);
    for (int i = 0; i < p->n; i++) src[i] = (Source){.t = (Table *)p->t[i], .base = p->base[i]};
    const SourceList list = {.src = src, .n = p->n, .width = width};
    EvalCtx in = *ctx;
    in.scope = &list;
    in.sel = (Select *)sub;
    const Scan all = {.sl = &list, .items = sub->from, .ctx = &in};
    uint8_t *use = arena_alloc(ctx->arena, (size_t)width + 1);
    bool *want = arena_alloc(ctx->arena, sizeof *want * ((size_t)p->t[k]->ncols + 1));
    cold_columns_used(&all, use, width);
    for (int c = 0; c < p->t[k]->ncols; c++) want[c] = use[p->base[k] + c] || c == p->t[k]->ipk;
    return want;
}

/* The rows of the subquery's table k with these keys, in a stand-in of their own. */
static Table *read_rows(const EvalCtx *outside, const Select *sub, const Parts *p, int k, const Expr *keys) {
    Db *db = outside->db;
    Table *t = sub_table(outside, sub, k), *to = t && in_file(t) ? cold_source(db, t) : NULL;
    if (!to) return NULL;
    const Source src = {.name = t->name, .t = to};
    const SourceList list = {.src = (Source *)&src, .n = 1, .width = to->ncols + 1};
    EvalCtx ctx = *outside;
    ctx.scope = &list;
    ctx.sel = (Select *)sub;
    Scan sc;
    scan_init(&sc, &list, &sub->from[k], &ctx);
    sc.can_cover = p->n == 1;
    sc.look_most = t->root_rows / 6; /* (each takes a fraction of a run) */
    Need need = {0};
    bool ok = true;
    if (!cold_find_need(&sc, t, keys, &need, &ok) || !ok || !need.ids || !cold_charge(t, cold_cost(db, t, &need))) return NULL;
    need.want = columns_read(outside, sub, p, k);
    if (!cold_read(db, t, to, &need)) return NULL;
    to->origin = NULL; /* (a table like any other, but not in the catalog) */
    return to;
}

static void hold(EvalCtx *ctx, Select *sub, ColdHold *h) {
    Db *db = ctx->db;
    Arena *a = ctx->arena;
    Parts p;
    Link l;
    h->off = true;
    if (!parts_of(ctx, sub, &p) || !next_link(&p, sub, 0, &l)) return; /* (it was read by now) */
    vec_push(&db->sub_groups, &h->heap);
    keymap_init(&h->heap.keys);
    unsigned held = 0;
    Table *rows[MOST_TABLES] = {0};
    for (bool more = true; more;) {
        const Table *from = held ? rows[l.from] : h->from->t;
        Expr **key = arena_alloc_raw(a, sizeof *key * (from->rows.len + 1));
        int n = 0;
        if (held) {
            KeyMap seen;
            keymap_init(&seen);
            for (size_t i = 0; i < from->rows.len; i++) add_key(a, &seen, column_at(from, from->rows.items[i], l.from_col), key, &n);
            keymap_free(&seen);
        } else if (!outer_keys(ctx, h, key, &n)) {
            return;
        }
        const Expr *keys = n ? keys_term(a, l.in, l.col, key, n, p.t[l.k]) : NULL;
        rows[l.k] = keys ? read_rows(ctx, sub, &p, l.k, keys) : NULL;
        if (!rows[l.k]) break; /* (what is held so far serves as well) */
        held |= 1u << l.k;
        more = next_link(&p, sub, held, &l);
    }
    if (!held) return;
    h->off = false;
    h->held = held;
    for (int k = 0; k < p.n; k++) {
        if (!rows[k]) continue;
        sub->from[k].kept = rows[k];
        cold_hold_for(db, rows[k], sub);
    }
    sub->ready = NULL;
    sub->lookup = NULL;
    sub->plan = NULL;
}

void cold_hold_lost(Select *sub) {
    ColdHold *h = sub->hold;
    for (int k = 0; k < sub->nfrom && k < MOST_TABLES; k++) {
        if (h->held >> k & 1) sub->from[k].kept = NULL;
    }
    h->off = true;
    h->held = 0;
    sub->ready = NULL;
    sub->lookup = NULL;
    sub->plan = NULL;
}

bool cold_held(EvalCtx *ctx, Select *sub) {
    ColdHold *h = sub->hold;
    if (!h) h = sub->hold = plan(ctx, sub);
    if (h->off) return false;
    if (!h->held) {
        if (++h->runs >= h->enough) hold(ctx, sub, h);
        if (!h->held) return false;
    }
    Value v;
    if (eval_quiet(ctx, &h->out, &v) && (v.type == VT_NULL || keymap_find(&h->heap.keys, &v, 1) != SIZE_MAX)) return true;
    cold_hold_lost(sub);
    return false;
}

/* Is a subquery in e run for each row, on such a table? */
static bool asks(EvalCtx *ctx, Expr *e) {
    if (!e) return false;
    if (e->sub) {
        ColdHold h;
        return (e->kind == EX_SUBQUERY || e->kind == EX_EXISTS) && check_unrun(ctx, e) && e->sub->correlated && table_by_key(ctx, e->sub, &h);
    }
    if (asks(ctx, e->a) || asks(ctx, e->b) || asks(ctx, e->c)) return true;
    for (int i = 0; i < e->nargs; i++) {
        if (asks(ctx, e->args[i])) return true;
    }
    return false;
}

bool cold_hold_wanted(EvalCtx *ctx) {
    Select *s = ctx->sel;
    if (!s || !s->subs) return false;
    bool any = asks(ctx, s->where);
    for (int i = 0; i < s->ncols && !any; i++) any = asks(ctx, s->cols[i].e);
    for (int i = 0; i < s->norder && !any; i++) any = asks(ctx, s->order[i].e);
    return any;
}
