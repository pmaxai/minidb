/* A join level found by the sides of an OR: ON m.sender = u.id OR
 * m.receiver = u.id, or by the values of a list: u.id IN (m.sender,
 * m.receiver). Each side finds its rows as a level with that condition alone
 * does (access.c); one that reads only tables before the level is true for
 * all of its rows or none, one that reads only this table for the same rows
 * each time; one that asks for a subquery's values (c.id IN (SELECT …)) finds
 * the rows of each. Every row comes once. Where SQLite does the same and the table
 * is small (Scan.or_order), the rows come as there: side by side, those of
 * each in the order of its index; else in the order of the table. */
#include "access_int.h"
#include "narrow_int.h"
#include "util.h"

#include <string.h>

enum { SIDES = 32, SMALL = ROWS_FROM(16), SHARE = 4 /* a side with more than every 4th row is not worth it */ };

typedef struct Side {
    enum { SIDE_FINDS, SIDE_ASKS, SIDE_LISTS, SIDE_VALUES } how;
    int group;            /* which of the OR's sides this is (part of): an IN list has several */
    const Expr *w;
    LevelPath path;       /* SIDE_FINDS, SIDE_VALUES: by one of them */
    Expr *value;          /* SIDE_VALUES: … this */
    const uint32_t *own;  /* SIDE_LISTS: its nown rows, once made */
    size_t nown;
    const Expr **tests;   /* order: … the ntests parts of an AND that can be tested at this level */
    int ntests;
} Side;

struct SidesLevel {
    Side *at;
    int n, ngroups;
    const OrOrder *order; /* NULL: the table's */
    bool useless;         /* a side has too many rows */
    uint32_t *rows;       /* this round's, room for so many */
    size_t len, room;
    uint32_t *mark, round; /* order: the last round that each row was found in */
};

static bool is(const Expr *e, OpKind op) { return e->kind == EX_BINARY && e->op == op; }

/* own column IN (SELECT …), of the levels before or of no row: finds its
 * rows as `own column = value` for each of the values. */
static bool by_values(Scan *sc, int k, Side *s, const Expr *w) {
    if (w->kind != EX_IN || !w->sub || w->negated || w->rown || w->coll || w->a->kind != EX_COLUMN || access_level_col(sc->sl, k, w->a) < 0) return false;
    const uint32_t need = access_sub_reads(sc->sl, w->sub);
    for (int i = 0; i < sc->sl->n; i++) {
        if ((need >> i & 1) && (sc->lvl ? sc->lvl[i] >= sc->lvl[k] : i >= k)) return false;
    }
    Arena *a = sc->ctx->arena;
    Expr *eq = arena_alloc(a, sizeof *eq);
    s->value = arena_alloc(a, sizeof *s->value);
    *s->value = (Expr){.kind = EX_LITERAL, .off = w->off, .end = w->end};
    *eq = (Expr){.kind = EX_BINARY, .op = OP_EQ, .a = w->a, .b = s->value, .off = w->off, .end = w->end};
    return level_path_for(sc, k, eq, &s->path);
}

/* The parts of a side that read no table of a later level: its row is not
 * there yet. */
static void add_tests(const Scan *sc, int k, Side *s, const Expr *w) {
    if (is(w, OP_AND)) {
        add_tests(sc, k, s, w->a);
        add_tests(sc, k, s, w->b);
        return;
    }
    const uint32_t reads = access_reads(sc->sl, w);
    for (int i = 0; i < sc->sl->n; i++) {
        if ((reads >> i & 1) && (sc->lvl ? sc->lvl[i] > sc->lvl[k] : i > k)) return;
    }
    s->tests = arena_realloc(sc->ctx->arena, s->tests, sizeof *s->tests * (size_t)s->ntests, sizeof *s->tests * (size_t)(s->ntests + 1));
    s->tests[s->ntests++] = w;
}

static bool add_side(Scan *sc, int k, struct SidesLevel *o, const Expr *w) {
    if (o->n == SIDES) return false;
    Side *s = &o->at[o->n++];
    s->w = w;
    s->group = o->ngroups;
    if (o->order && is(w, OP_AND)) add_tests(sc, k, s, w);
    if (access_key_ok(sc->sl, sc->lvl, k, w)) {
        s->how = SIDE_ASKS;
    } else if (level_path_for(sc, k, w, &s->path)) {
        s->how = SIDE_FINDS;
    } else if (by_values(sc, k, s, w)) {
        s->how = SIDE_VALUES;
    } else if (access_local_to(sc->sl, k, w) && early_plain(w)) {
        s->how = SIDE_LISTS;
    } else {
        return false;
    }
    return true;
}

/* x IN (a, b): x = +a OR x = +b (a list's values have no affinity: a column
 * of x's own is compared the same without the +, and can be looked up). */
static int values_of(Arena *a, const Expr *in, const Expr **at, int n, int max) {
    for (int i = 0; i < in->nargs; i++, n++) {
        if (n >= max) continue;
        Expr *value = in->args[i], *w = arena_alloc(a, sizeof *w);
        if (value->kind != EX_COLUMN || access_expr_aff(in->a) != value->aff) {
            value = arena_alloc(a, sizeof *value);
            *value = (Expr){.kind = EX_UNARY, .op = OP_POS, .a = in->args[i], .konst = in->args[i]->konst, .off = in->off, .end = in->end};
        }
        *w = (Expr){.kind = EX_BINARY, .op = OP_EQ, .a = in->a, .b = value, .coll = in->coll, .off = in->off, .end = in->end};
        at[n] = w;
    }
    return n;
}

static bool is_list(const Expr *w) { return w->kind == EX_IN && !w->negated && !w->rown && !w->sub; }

int or_sides_of(Arena *a, const Expr *w, const Expr **at, int n, int max) {
    if (is(w, OP_OR)) return or_sides_of(a, w->b, at, or_sides_of(a, w->a, at, n, max), max);
    if (is_list(w)) return values_of(a, w, at, n, max);
    if (n < max) at[n] = w;
    return n + 1;
}

static bool add_values(Scan *sc, int k, struct SidesLevel *o, const Expr *in) {
    const Expr *at[SIDES];
    const int n = values_of(sc->ctx->arena, in, at, 0, SIDES);
    for (int i = 0; i < n; i++) {
        if (n > SIDES || !add_side(sc, k, o, at[i])) return false;
    }
    return true;
}

static bool add_sides(Scan *sc, int k, struct SidesLevel *o, const Expr *w) {
    if (is(w, OP_OR)) return add_sides(sc, k, o, w->a) && add_sides(sc, k, o, w->b);
    const bool ok = (is_list(w) && !access_local_to(sc->sl, k, w) && add_values(sc, k, o, w)) || add_side(sc, k, o, w);
    o->ngroups++;
    return ok;
}

struct SidesLevel *sides_level_find(Scan *sc, int k) {
    const Table *t = sc->sl->src[k].t;
    const OrOrder *order = sc->or_order ? sc->or_order[k] : NULL;
    const Expr *w;
    int from;
    if (sc->rj || t->gen || t->stream || t->fts || t->rows.len < (order ? 2 : SMALL)) return NULL;
    for (int i = 0; access_term(sc, i, &w, &from); i++) {
        if ((!is(w, OP_OR) && w->kind != EX_IN) || (order && w != order->sides) || (from != k && (sc->fills[k] || sc->fills[from]))) continue;
        if (!order && (access_key_ok(sc->sl, sc->lvl, k, w) || access_local_to(sc->sl, k, w))) continue;
        struct SidesLevel *o = arena_alloc(sc->ctx->arena, sizeof *o);
        o->at = arena_alloc(sc->ctx->arena, sizeof *o->at * SIDES);
        o->order = order;
        bool ok = true;
        for (int j = 0; order && j < order->n && ok; j++) ok = add_sides(sc, k, o, order->at[j].w);
        if (order) o->mark = arena_alloc(sc->ctx->arena, sizeof *o->mark * t->rows.len);
        else ok = add_sides(sc, k, o, w);
        if (ok) return o;
    }
    return NULL;
}

double sides_level_expected(const Scan *sc, int k, const struct SidesLevel *o) {
    const Table *t = sc->sl->src[k].t;
    double sum = 0;
    for (int i = 0; i < o->n; i++) {
        const LevelPath *p = &o->at[i].path;
        const bool column = (p->kind == LP_INDEX && !p->keyed) || (p->kind == LP_HASH && p->col >= 0);
        if (o->at[i].how != SIDE_FINDS || p->kind == LP_RANGE) return (double)t->rows.len;
        sum += column ? own_per_key(t, p->col, sc->ctx->arena) : 1;
    }
    return sum;
}

/* 1: w is true for row r of level k (NULL: whatever row it has), 0: not,
 * -1: it gives an error. */
static int holds(Scan *sc, int k, const Expr *w, const Row *r) {
    Value v;
    if (r) scan_fill(sc, k, r);
    return !eval_quiet(sc->ctx, w, &v) ? -1 : value_truth(v) == 1;
}

/* The rows for which a condition on this table alone holds; false: more than
 * `most`, or an error. */
static bool list_rows(Scan *sc, int k, Side *s, size_t most) {
    const Table *t = sc->sl->src[k].t;
    uint32_t *list = arena_alloc_raw(sc->ctx->arena, sizeof *list * (most + 1));
    for (size_t i = 0; i < t->rows.len; i++) {
        const int yes = holds(sc, k, s->w, t->rows.items[i]);
        if (yes < 0 || (yes && s->nown == most)) return false;
        if (yes) list[s->nown++] = (uint32_t)i;
    }
    s->own = list;
    return true;
}

static void add_rows(Scan *sc, struct SidesLevel *o, const uint32_t *list, size_t from, size_t n) {
    if (!n) return;
    if (o->len + n > o->room) {
        const size_t room = (o->len + n) * 2;
        uint32_t *rows = arena_alloc_raw(sc->ctx->arena, sizeof *rows * room);
        if (o->len) memcpy(rows, o->rows, sizeof *rows * o->len);
        o->rows = rows;
        o->room = room;
    }
    if (list) memcpy(o->rows + o->len, list + from, sizeof *list * n);
    for (size_t i = 0; i < n && !list; i++) o->rows[o->len + i] = (uint32_t)(from + i);
    o->len += n;
}

/* The rows that p finds now; false: not known. */
static bool add_found(Scan *sc, int k, struct SidesLevel *o, LevelPath *p) {
    level_path_rows(sc, k, p);
    if (p->mode == LM_ALL) return false;
    if (p->mode == LM_LIST) add_rows(sc, o, p->list, 0, p->n);
    else add_rows(sc, o, NULL, p->from, p->to - p->from);
    return true;
}

/* … for each value of the subquery. One that reads no row has the same
 * each time: its rows are kept. */
static bool add_values_found(Scan *sc, int k, struct SidesLevel *o, Side *s) {
    const Table *t = sc->sl->src[k].t;
    const int col = access_level_col(sc->sl, k, s->w->a);
    const size_t from = o->len;
    Value *vals;
    int n;
    if (s->own) {
        add_rows(sc, o, s->own, 0, s->nown);
        return true;
    }
    if (!narrow_in_values(sc->ctx, s->w, col == t->ncols || col == t->ipk ? AFF_INTEGER : s->w->a->aff, narrow_lookups_max(t), true, &vals, &n)) return false;
    for (int i = 0; i < n; i++) {
        s->value->lit = vals[i];
        if (!add_found(sc, k, o, &s->path)) return false;
    }
    if (s->w->sub->correlated) return true;
    uint32_t *own = arena_alloc_raw(sc->ctx->arena, sizeof *own * (o->len - from + 1));
    if (o->len > from) memcpy(own, o->rows + from, sizeof *own * (o->len - from));
    s->own = own;
    s->nown = o->len - from;
    return true;
}

static bool passes(Scan *sc, int k, const Side *s, const Row *r) {
    for (int i = 0; i < s->ntests; i++) {
        if (!holds(sc, k, s->tests[i], r)) return false;
    }
    return true;
}

/* The rows from `from` on, a side's, as SQLite has them: without those that
 * it does not hold for (another one may find them) and those of the sides
 * before it, in the order of its index. */
static void in_its_order(Scan *sc, int k, struct SidesLevel *o, const Side *s, size_t from) {
    const Table *t = sc->sl->src[k].t;
    const TableKey *key = o->order->at[s->group].key;
    size_t n = from;
    for (size_t i = from; i < o->len; i++) {
        const uint32_t r = o->rows[i];
        if (o->mark[r] == o->round || !passes(sc, k, s, t->rows.items[r])) continue;
        o->mark[r] = o->round;
        o->rows[n++] = r;
    }
    o->len = n;
    if (n < from + 2) return;
    if (key) rows_by_key(t, key, o->rows + from, n - from);
    else u32_sort(o->rows + from, n - from);
}

/* Few numbers in order, each once. */
static size_t sort_few(uint32_t *v, size_t n) {
    size_t m = 0;
    for (size_t i = 0; i < n; i++) {
        const uint32_t x = v[i];
        size_t at = m;
        while (at && v[at - 1] > x) at--;
        if (at && v[at - 1] == x) continue;
        memmove(v + at + 1, v + at, sizeof *v * (m - at));
        v[at] = x;
        m++;
    }
    return m;
}

static size_t sort_once(uint32_t *v, size_t n) {
    if (!n) return 0;
    if (n <= 16) return sort_few(v, n);
    size_t m = 1;
    u32_sort(v, n);
    for (size_t i = 1; i < n; i++) {
        if (v[i] != v[m - 1]) v[m++] = v[i];
    }
    return m;
}

bool sides_level_rows(Scan *sc, int k, struct SidesLevel *o, const uint32_t **list, size_t *n) {
    size_t from = 0;
    if (o->useless) return false;
    o->len = 0;
    o->round++;
    for (int i = 0; i < o->n; i++) {
        Side *s = &o->at[i];
        if (s->how == SIDE_ASKS) {
            if (holds(sc, k, s->w, NULL)) return false; /* (all rows; or ON reports the error) */
        } else if (s->how == SIDE_LISTS) {
            if (!s->own && !list_rows(sc, k, s, sc->sl->src[k].t->rows.len / (o->order ? 1 : SHARE))) {
                o->useless = true;
                return false;
            }
            add_rows(sc, o, s->own, 0, s->nown);
        } else if (!(s->how == SIDE_VALUES ? add_values_found(sc, k, o, s) : add_found(sc, k, o, &s->path))) {
            return false;
        }
        if (o->order && (i + 1 == o->n || o->at[i + 1].group != s->group)) {
            in_its_order(sc, k, o, s, from);
            from = o->len;
        }
    }
    if (!o->order) o->len = sort_once(o->rows, o->len);
    *list = o->rows;
    *n = o->len;
    return true;
}

void sides_level_note(const Scan *sc, int k, const struct SidesLevel *o, const char *outer) {
    enum { SHOWN = 4 };
    StrBuf how = {0};
    for (int i = 0; i < o->n && i < SHOWN; i++) {
        char one[400] = "a condition";
        if (o->at[i].how == SIDE_FINDS || o->at[i].how == SIDE_VALUES) level_path_describe(sc, k, &o->at[i].path, one, sizeof one);
        else if (o->at[i].how == SIDE_LISTS) memcpy(one, "SCAN", sizeof "SCAN");
        sb_printf(&how, "%s%s", i ? ", " : "", one);
    }
    plan_note(sc->ctx->db, "%sSEARCH %s USING MULTI-INDEX OR (%s%s)", outer, sc->sl->src[k].name, sb_cstr(&how), o->n > SHOWN ? ", …" : "");
    sb_free(&how);
}
