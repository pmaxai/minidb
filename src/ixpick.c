/* Which index finds the rows of a one-table scan (scan_pick), and which
 * gives them in the order asked for (scan_order_index).
 *
 * An index helps with the conditions on its first items (columns, or
 * expressions, each under its collation): equalities on leading ones (one
 * of them may be an IN list), then bounds on the next. A partial one only
 * where WHERE implies its own condition; it may then also be read whole.
 * Candidates are tried in the order of how many rows SQLite would expect
 * from each; the number of rows an index really has for its conditions is
 * known from two binary searches, so when the first finds many, others get
 * their chance. */
#include "narrow_int.h"
#include "xvals.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { ROWID = -1, EXPRESSION = -2 };

typedef struct Term {
    const Expr *w;      /* the condition */
    const Expr *e;      /* its side on the table (NULL: not usable): */
    int col;            /* … that column, ROWID or EXPRESSION */
    enum { T_EQ, T_IN, T_RANGE } how;
    int coll, aff;
    const Expr *eq, *lo, *hi; /* the other sides */
    bool lo_strict, hi_strict;
    int converts;       /* values of its side that the comparison converts (XV_…): only an index that has none of them */
    bool ready;         /* the values are made: */
    bool none;          /* … no row can match (a NULL) */
    bool exact;         /* … a row matches exactly if its value is among them */
    Value v, lov, hiv;
    Value *in;          /* IN: sorted, each once */
    int nin;
} Term;

typedef struct Terms {
    Term t[AND_TERMS];
    int n;
    bool all;           /* these are all of WHERE */
} Terms;

/* An index: one of the table's column indexes, or one that needs values of
 * its own (xvals.h). Both NULL: the rowids. */
typedef struct Index {
    const TableKey *k;
    const XPath *xp;
    bool unique;
    int n; /* items */
} Index;

/* A way to find rows. */
typedef struct Pick {
    Index ix;
    int n;              /* its first items with one value or a list: by terms at[0..n) */
    int in;             /* the one with the list (-1: none) */
    bool range;         /* the next item is bounded: by all bounds on it */
    bool whole;         /* a partial index without conditions on its items */
    uint32_t on_items;  /* the terms on its items, */
    uint32_t holds;     /* … those that are the condition of a partial index, */
    uint32_t used;      /* … both */
    int est;            /* 10 * log2 of the rows expected */
    unsigned char at[AND_TERMS];
} Pick;

typedef struct Found {
    const uint32_t *pos; /* NULL: the rows [from, from + n) */
    size_t n, from;
} Found;

enum { ALL = 200 }; /* (SQLite: every table has about 2^20 rows) */

static const Expr *bare(const Expr *e) { /* (the comparison has its collation) */
    while (e->kind == EX_COLLATE) e = e->a;
    return e;
}

/* e as a side of the condition x that depends on the row: a column, or
 * with exprs any expression. */
static bool own_side(const Expr *e, const Table *t, bool exprs, Term *x) {
    e = bare(e);
    if (e->kind == EX_COLUMN) {
        if (e->depth || e->col < -1) return false;
        x->col = e->col == t->ipk ? ROWID : e->col;
        x->aff = x->col < 0 ? AFF_INTEGER : e->aff;
    } else {
        if (!exprs || e->kind == EX_ROW || narrow_fixed(e)) return false;
        x->col = EXPRESSION;
        x->aff = expr_affinity_of(e);
    }
    x->e = e;
    return true;
}

static bool sides(const Expr *w, const Table *t, bool exprs, Term *x) {
    if (w->kind == EX_BETWEEN) {
        if (w->negated || w->coll_lo != w->coll_hi || !own_side(w->a, t, exprs, x) || !narrow_fixed(w->b) || !narrow_fixed(w->c)) return false;
        x->how = T_RANGE;
        x->lo = w->b;
        x->hi = w->c;
        x->converts = narrow_converts(w->b, x->aff) | narrow_converts(w->c, x->aff);
    } else if (w->kind == EX_IN) {
        if (w->negated || (!w->sub && w->nargs < 1) || !own_side(w->a, t, exprs, x)) return false;
        for (int i = 0; i < w->nargs; i++) {
            if (!w->args[i]->konst) return false;
        }
        x->how = T_IN;
    } else if (w->kind == EX_BINARY && (w->op == OP_EQ || w->op == OP_IS || (w->op >= OP_LT && w->op <= OP_GE))) {
        const bool first = own_side(w->a, t, exprs, x) && narrow_fixed(w->b);
        if (!first && !(own_side(w->b, t, exprs, x) && narrow_fixed(w->a))) return false;
        const Expr *k = first ? w->b : w->a;
        x->converts = narrow_converts(k, x->aff);
        if (w->op == OP_EQ || w->op == OP_IS) {
            x->how = T_EQ;
            x->eq = k;
        } else {
            x->how = T_RANGE;
            const bool strict = w->op == OP_LT || w->op == OP_GT;
            if ((w->op == OP_LT || w->op == OP_LE) == first) x->hi = k, x->hi_strict = strict;
            else x->lo = k, x->lo_strict = strict;
        }
    } else {
        return false;
    }
    return true;
}

/* exprs: conditions on expressions count, too (there are indexes that may have them). */
static void find_terms(const Expr *where, const Table *t, bool exprs, Terms *ts) {
    const Expr *w[AND_TERMS];
    ts->n = narrow_terms(where, w, 0);
    ts->all = ts->n < AND_TERMS;
    for (int i = 0; i < ts->n; i++) {
        Term *x = &ts->t[i];
        memset(x, 0, sizeof *x);
        x->w = w[i];
        x->coll = w[i]->coll;
        if (!sides(w[i], t, exprs, x)) x->e = NULL;
    }
}

static int cmp_value(const void *a, const void *b) { return value_compare(*(const Value *)a, *(const Value *)b); }

/* The values of x's other side; false: it cannot be used after all. */
static bool make_values(EvalCtx *ctx, const Table *t, Term *x) {
    if (x->ready) return x->e;
    x->ready = true;
    bool ok = true;
    if (x->how == T_EQ) {
        ok = narrow_converted(ctx, x->eq, x->aff, &x->v);
        if (ok) x->v = value_coll_key(ctx->arena, x->v, x->coll);
        x->none = x->v.type == VT_NULL && x->w->op == OP_EQ;
        x->exact = true;
    } else if (x->how == T_IN) {
        ok = narrow_in_list(ctx, x->w, x->aff, narrow_lookups_max(t), &x->in, &x->nin);
        if (ok) {
            for (int i = 0; i < x->nin && x->coll; i++) x->in[i] = value_coll_key(ctx->arena, x->in[i], x->coll);
            qsort(x->in, (size_t)x->nin, sizeof *x->in, cmp_value);
            int n = 0;
            for (int i = 0; i < x->nin; i++) {
                if (!n || value_compare(x->in[i], x->in[n - 1]) != 0) x->in[n++] = x->in[i];
            }
            x->nin = n;
        }
    } else {
        ok = (!x->lo || narrow_converted(ctx, x->lo, x->aff, &x->lov)) && (!x->hi || narrow_converted(ctx, x->hi, x->aff, &x->hiv));
        if (!ok) x->lov = x->hiv = v_null();
        x->lov = value_coll_key(ctx->arena, x->lov, x->coll);
        x->hiv = value_coll_key(ctx->arena, x->hiv, x->coll);
        x->none = (x->lo && x->lov.type == VT_NULL) || (x->hi && x->hiv.type == VT_NULL);
        x->exact = narrow_plain_bound(x->lo ? &x->lov : NULL, x->aff) && narrow_plain_bound(x->hi ? &x->hiv : NULL, x->aff);
    }
    if (!ok) x->e = NULL;
    return ok;
}

static int log2x10(uint64_t n) { return n < 2 ? 0 : 10 * (63 - __builtin_clzll(n)); }

/* Rows left of `rows` by bounds: a quarter for each side, less for both. */
static int bounded(int rows, bool both) {
    const int less = rows - (both ? 60 : 20), least = rows - (both ? 2 : 1), r = less < 10 ? 10 : less;
    return r < least ? r : least;
}

/* Is e, a side of a condition or an ORDER BY term, col its column, item j
 * of ix, both under collation coll? */
static bool is_item(const Table *t, const Expr *e, int col, int coll, const Index *ix, int j) {
    if (!ix->xp && !ix->k) return col == ROWID && !coll;
    if (!ix->xp) return col >= 0 && col == ix->k->cols[j] && !coll && !key_coll(t, ix->k, j);
    const Expr *item = ix->xp->e[j];
    if (coll != ix->xp->coll[j]) return false;
    return item->kind == EX_COLUMN ? col >= 0 && col == item->col : col == EXPRESSION && xpath_same(e, item, 0);
}

/* The term number that fixes item j, else one with a list (*list), else -1. */
static int fixes(const Table *t, const Terms *ts, const Index *ix, int j, bool *list) {
    int in = -1;
    for (int i = 0; i < ts->n; i++) {
        const Term *x = &ts->t[i];
        if (!x->e || x->how == T_RANGE || (x->converts && !ix->xp) || !is_item(t, x->e, x->col, x->coll, ix, j)) continue;
        if (x->how == T_EQ) {
            *list = false;
            return i;
        }
        if (in < 0) in = i;
    }
    *list = true;
    return in;
}

/* The bounds on item j: a set of terms; *both: a lower and an upper one. */
static uint32_t bounds_on(const Table *t, const Terms *ts, const Index *ix, int j, bool *both) {
    uint32_t set = 0;
    bool lo = false, hi = false;
    for (int i = 0; i < ts->n; i++) {
        const Term *x = &ts->t[i];
        if (!x->e || x->how != T_RANGE || (x->converts && !ix->xp) || !is_item(t, x->e, x->col, x->coll, ix, j)) continue;
        set |= 1u << i;
        lo = lo || x->lo;
        hi = hi || x->hi;
    }
    *both = lo && hi;
    return set;
}

/* Does WHERE, with the terms ts, imply p (a partial index's condition, as
 * SQLite sees it)? The terms that are parts of p go into *holds. */
static bool implied(const Terms *ts, const Expr *p, uint32_t *holds) {
    if (p->kind == EX_BINARY && p->op == OP_AND) return implied(ts, p->a, holds) && implied(ts, p->b, holds);
    for (int i = 0; i < ts->n; i++) {
        const Expr *w = ts->t[i].w;
        const bool turned = w->kind == EX_BINARY && p->kind == EX_BINARY && w->op == p->op && (w->op == OP_EQ || w->op == OP_IS) && w->coll == p->coll &&
                            xpath_same(w->a, p->b, 0) && xpath_same(w->b, p->a, 0);
        if (!turned && !xpath_same(w, p, 0)) continue;
        *holds |= 1u << i;
        return true;
    }
    if (p->kind == EX_BINARY && p->op == OP_OR) {
        uint32_t part = 0; /* (a term that is one side of it says no more than that) */
        return implied(ts, p->a, &part) || implied(ts, p->b, &part);
    }
    if (p->kind == EX_BINARY && p->op == OP_ISNOT && p->b->kind == EX_LITERAL && p->b->lit.type == VT_NULL) {
        for (int i = 0; i < ts->n; i++) { /* (x = 5 is not true for a NULL) */
            const Term *x = &ts->t[i];
            if (x->e && !(x->how == T_EQ && x->w->op == OP_IS) && xpath_same(x->e, bare(p->a), 0)) return true;
        }
    }
    return false;
}

/* What the conditions do for index ix. */
static Pick pick_of(const Table *t, const Terms *ts, Index ix) {
    static const unsigned char fan[5] = {33, 32, 30, 28, 27}; /* rows of one key: 10, 9, 8, 7, 6 */
    Pick p = {.ix = ix, .in = -1};
    int lists = 0;
    if (ix.xp && ix.xp->where && !implied(ts, ix.xp->where, &p.holds)) {
        p.holds = 0;
        return p;
    }
    for (int j = 0; j < ix.n && j < AND_TERMS - 1; j++) {
        bool list = false, both;
        const int i = fixes(t, ts, &ix, j, &list);
        if (i >= 0 && !(list && p.in >= 0)) {
            if (list) p.in = j, lists = ts->t[i].w->sub ? 46 : log2x10((uint64_t)ts->t[i].w->nargs);
            p.at[p.n++] = (unsigned char)i;
            p.on_items |= 1u << i;
            continue;
        }
        const uint32_t b = bounds_on(t, ts, &ix, j, &both);
        p.on_items |= b;
        p.range = b != 0;
        p.est = b ? bounded(p.n ? fan[p.n < 5 ? p.n - 1 : 4] : ALL, both) + lists : 0;
        break;
    }
    if (!p.range) p.est = ix.unique && p.n == ix.n ? lists : (p.n ? fan[p.n < 5 ? p.n - 1 : 4] : ALL) + lists;
    if (ix.xp && ix.xp->where && !p.on_items) p.whole = true, p.est -= 10;
    p.used = p.on_items | p.holds;
    return p;
}

/* The tightest of the bounds in set (false: nothing lies between them). */
static bool tighten(const Terms *ts, uint32_t set, KeyProbe *q) {
    for (int i = 0; i < ts->n; i++) {
        const Term *x = &ts->t[i];
        if (!(set >> i & 1) || x->how != T_RANGE) continue;
        if (x->none) return false;
        const int lo = !x->lo ? -1 : !q->lo ? 1 : value_compare(x->lov, *q->lo);
        if (lo > 0 || (lo == 0 && x->lo_strict)) q->lo = &x->lov, q->lo_strict = x->lo_strict;
        const int hi = !x->hi ? 1 : !q->hi ? -1 : value_compare(x->hiv, *q->hi);
        if (hi < 0 || (hi == 0 && x->hi_strict)) q->hi = &x->hiv, q->hi_strict = x->hi_strict;
    }
    return true;
}

/* The rows of a list of rowids, or between bounds. */
static bool find_rowids(Scan *sc, Table *t, const Terms *ts, const Pick *p, Found *f) {
    if (p->in < 0) {
        KeyProbe q = {0};
        size_t to;
        *f = (Found){0};
        if (!tighten(ts, p->on_items, &q)) return true;
        if (!colidx_rowid_span(t, q.lo, q.lo_strict, q.hi, q.hi_strict, &f->from, &to)) return false;
        f->n = to - f->from;
        return true;
    }
    int64_t *id;
    int n;
    if (!colidx_rowid_ordered(t) || !narrow_rowids(sc->ctx, ts->t[p->at[0]].w, narrow_lookups_max(t), &id, &n)) return false;
    uint32_t *pos = arena_alloc_raw(sc->ctx->arena, ((size_t)n + 1) * sizeof *pos);
    size_t m = 0;
    for (int i = 0; i < n; i++) {
        size_t lo = 0, hi = t->rows.len;
        while (lo < hi) {
            const size_t mid = (lo + hi) / 2;
            if (t->rows.items[mid]->rowid < id[i]) lo = mid + 1;
            else hi = mid;
        }
        if (lo < t->rows.len && t->rows.items[lo]->rowid == id[i]) pos[m++] = (uint32_t)lo;
    }
    *f = (Found){.pos = pos, .n = m};
    return true;
}

/* The rows p finds; false if it cannot now. */
static bool find(Scan *sc, Table *t, Terms *ts, const Pick *p, Found *f) {
    EvalCtx *ctx = sc->ctx;
    if (!p->ix.k && !p->ix.xp) {
        if (p->in < 0) {
            for (int i = 0; i < ts->n; i++) {
                if ((p->on_items >> i & 1) && !make_values(ctx, t, &ts->t[i])) return false;
            }
        }
        return find_rowids(sc, t, ts, p, f);
    }
    static const uint32_t none = 0;
    *f = (Found){.pos = &none};
    for (int i = 0; i < ts->n; i++) {
        if ((p->on_items >> i & 1) && !make_values(ctx, t, &ts->t[i])) return false;
    }
    const XPath *xp = p->ix.xp;
    Table *v = xp ? xvals_table(ctx->db, t, xp) : t; /* (positions there are positions in t) */
    if (!v) return false;
    const TableKey *k = xp ? &v->indexes.items[0] : p->ix.k;
    for (int i = 0; i < ts->n && xp; i++) {
        const Term *x = &ts->t[i];
        if (!(p->on_items >> i & 1) || !x->converts) continue;
        int j = 0;
        while (j < p->n && p->at[j] != i) j++;
        if (xvals_have(t, xp, j, x->converts)) return false;
    }
    Value vals[AND_TERMS + 1], *eq = vals;
    KeyProbe q = {.eq = vals, .neq = p->n};
    if (xp && xp->where) vals[0] = v_int(1), eq++, q.neq++;
    for (int j = 0; j < p->n; j++) { /* (none of its rows if one is never true) */
        const Term *x = &ts->t[p->at[j]];
        if (x->none) return true;
        if (j != p->in) eq[j] = x->v;
    }
    if (!tighten(ts, p->on_items, &q)) return true;
    if (p->in < 0) return colidx_find(v, k, &q, ctx->arena, &f->pos, &f->n);
    const Term *x = &ts->t[p->at[p->in]];
    uint32_t *pos = NULL;
    size_t cap = 0;
    for (int i = 0; i < x->nin; i++) {
        const uint32_t *run;
        size_t m;
        eq[p->in] = x->in[i];
        if (!colidx_find(v, k, &q, ctx->arena, &run, &m)) return false;
        if (f->n + m > cap) {
            const size_t c = (f->n + m) * 2 + 16;
            pos = arena_realloc(ctx->arena, pos, cap * sizeof *pos, c * sizeof *pos);
            cap = c;
        }
        if (m) memcpy(pos + f->n, run, m * sizeof *pos); /* pos is NULL until a key matches */
        f->n += m;
    }
    if (pos) f->pos = pos;
    return true;
}

static const char *item_name(const Table *t, const Index *ix, int j) {
    const Expr *e = ix->xp ? ix->xp->e[j] : NULL;
    if (e) return e->kind == EX_COLUMN ? t->cols[e->col].name : "<expr>";
    return ix->k ? t->cols[ix->k->cols[j]].name : "rowid";
}

/* EXPLAIN QUERY PLAN's text of p's conditions, as SQLite writes them. */
static const char *conditions(const Table *t, const Terms *ts, const Pick *p, Arena *a) {
    StrBuf sb = {0};
    if (p->whole) return "";
    sb_puts(&sb, " (");
    for (int j = 0; j < p->n; j++) sb_printf(&sb, "%s%s=?", j ? " AND " : "", item_name(t, &p->ix, j));
    if (p->range) {
        const char *c = item_name(t, &p->ix, p->n);
        KeyProbe q = {0};
        tighten(ts, p->on_items, &q);
        if (q.lo) sb_printf(&sb, "%s%s>?", p->n ? " AND " : "", c);
        if (q.hi) sb_printf(&sb, "%s%s<?", p->n || q.lo ? " AND " : "", c);
    }
    sb_puts(&sb, p->in >= 0 ? ") FOR IN-LIST" : ")");
    const char *s = arena_strndup(a, sb_cstr(&sb), sb.len);
    sb_free(&sb);
    return s;
}

/* EXPLAIN's line of the index used; notes from plan_at on are of
 * subqueries that gave values: they go after it. */
static void note(Scan *sc, const Table *t, const Index *ix, bool search, const char *how, size_t plan_at, bool again) {
    Db *db = sc->ctx->db;
    if (!db || !db->plan) return;
    const char **line = db->plan->items;
    if (again && sc->note_at < db->plan->len) { /* (another index instead: its line goes) */
        plan_at = sc->note_at;
        db->plan->len--;
        memmove(line + plan_at, line + plan_at + 1, sizeof *line * (db->plan->len - plan_at));
    }
    const size_t n = db->plan->len;
    char name[160] = "INTEGER PRIMARY KEY";
    if (ix->xp && !ix->xp->key) snprintf(name, sizeof name, "INDEX %s", ix->xp->name);
    else if (ix->xp || ix->k) colidx_describe_key(t, ix->xp ? ix->xp->key : ix->k, name, sizeof name);
    plan_note(db, "%s %s USING %s%s", search ? "SEARCH" : "SCAN", sc->sl->src[0].name, name, how);
    sc->note_at = SIZE_MAX;
    if (db->plan->len != n + 1) return; /* (it is there already: a subquery run again) */
    line = db->plan->items;
    const char *last = line[n];
    memmove(line + plan_at + 1, line + plan_at, sizeof *line * (n - plan_at));
    line[plan_at] = last;
    sc->note_at = plan_at;
}

/* The scan reads the positions pos[0..n) of index ix, whose first `fixed`
 * items have one value in all of them. */
static void read_index(Scan *sc, const Table *t, const Index *ix, const uint32_t *pos, size_t n, int fixed) {
    sc->narrowed = true;
    sc->ix = pos;
    sc->ix_n = n;
    sc->next = 0;
    sc->ix_key = NULL;
    sc->ix_nkey = 0;
    sc->ix_neq = fixed;
    sc->xp = ix->xp;
    if (ix->k) sc->ix_key = colidx_key_of(t, ix->k, &sc->ix_nkey);
}

/* Do the rows p finds pass all of WHERE? */
static bool all_exact(const Terms *ts, const Pick *p) {
    uint32_t exact = p->holds;
    for (int i = 0; i < ts->n; i++) exact |= ts->t[i].exact ? 1u << i : 0;
    return ts->all && (p->used & exact) == (1u << ts->n) - 1;
}

/* The scan reads what p found. */
static void take(Scan *sc, Table *t, const Terms *ts, const Pick *p, const Found *f, size_t plan_at) {
    const bool again = sc->picked;
    if (f->pos) {
        read_index(sc, t, &p->ix, f->pos, f->n, p->in >= 0 ? p->in : p->n);
    } else {
        read_index(sc, t, &(Index){0}, NULL, 0, 0);
        sc->next = f->from;
        sc->end = f->from + f->n;
    }
    sc->picked = true;
    sc->exact = all_exact(ts, p);
    note(sc, t, &p->ix, !p->whole, conditions(t, ts, p, sc->ctx->arena), plan_at, again);
}

/* t's index number i (keys, others, automatic ones, those with values of
 * their own: nxp of them); false after the last. */
static bool index_at(const Table *t, const XPath *xp, int nxp, size_t i, Index *ix) {
    *ix = (Index){.unique = i < t->keys.len};
    if (i < t->keys.len) {
        ix->k = &t->keys.items[i];
    } else if ((i -= t->keys.len) < t->indexes.len) {
        ix->k = &t->indexes.items[i];
    } else {
        i -= t->indexes.len;
        const size_t autos = __atomic_load_n(&t->auto_keys.len, __ATOMIC_ACQUIRE);
        if (i < autos) {
            ix->k = &t->auto_keys.items[i];
        } else if (i - autos < (size_t)nxp) {
            ix->xp = &xp[i - autos];
            ix->unique = ix->xp->unique;
            ix->n = ix->xp->n;
            return true;
        } else {
            return false;
        }
    }
    ix->n = ix->k->n;
    return true;
}

static bool declared(const Table *t, const Index *ix) {
    return ix->xp || !(ix->k >= t->auto_keys.items && ix->k < t->auto_keys.items + t->auto_keys.len);
}

enum { PICKS = 32 };

static int picks(const Table *t, const XPath *xp, int nxp, const Terms *ts, Pick *out) {
    int n = 0;
    Index ix;
    for (size_t i = 0; n < PICKS - 2 && index_at(t, xp, nxp, i, &ix); i++) {
        const Pick p = pick_of(t, ts, ix);
        if (p.used && (p.n || declared(t, &ix))) out[n++] = p; /* (bounds alone: no automatic index, as SQLite) */
    }
    bool list, both;
    ix = (Index){.n = 1};
    const int in = fixes(t, ts, &ix, 0, &list);
    const uint32_t b = bounds_on(t, ts, &ix, 0, &both);
    if (in >= 0 && list) {
        out[n++] = (Pick){.ix = ix, .n = 1, .in = 0, .on_items = 1u << in, .used = 1u << in, .at = {(unsigned char)in}, .est = ts->t[in].w->sub ? 46 : log2x10((uint64_t)ts->t[in].w->nargs)};
    } else if (b) {
        out[n++] = (Pick){.ix = ix, .in = -1, .range = true, .on_items = b, .used = b, .est = bounded(ALL, both)};
    }
    return n;
}

/* A correlated subquery runs once per outer row: an automatic index (sorted
 * the second time it is wanted) beats a scan each. */
static bool automatic(Table *t, const Terms *ts, Pick *p) {
    if (t->auto_index || t->rows.len < 256) return false;
    for (int i = 0; i < ts->n; i++) {
        const Term *x = &ts->t[i];
        if (!x->e || x->how != T_EQ || x->col < 0 || x->coll || x->eq->konst || x->converts) continue;
        colidx_auto_add(t, x->col);
        const TableKey *k = colidx_key_for(t, x->col);
        if (!k) return false;
        *p = pick_of(t, ts, (Index){.k = k, .n = k->n});
        return p->n > 0;
    }
    return false;
}

/* The first ORDER BY term is the column that p's index is sorted by after
 * those with one value (by its name: only a hint). */
static bool in_order(const Scan *sc, const Table *t, const Pick *p) {
    const Select *q = sc->ctx->sel;
    if (!q || q->from != sc->items || !q->norder || (!p->ix.k && !p->ix.xp) || p->n >= p->ix.n) return false;
    const Expr *e = q->order[0].e, *item = p->ix.xp ? p->ix.xp->e[p->n] : NULL;
    if (item && item->kind != EX_COLUMN) return false;
    return e->kind == EX_COLUMN && e->name && table_find_column(t, e->name) == (item ? item->col : p->ix.k->cols[p->n]);
}

bool scan_pick(Scan *sc, Table *t, const Expr *where) {
    if (!where) return false;
    Db *db = sc->ctx->db;
    int nxp;
    const XPath *xp = xpaths_of(db, t, &nxp);
    Terms ts;
    find_terms(where, t, nxp > 0, &ts);
    const size_t plan_at = db && db->plan ? db->plan->len : 0;
    Pick p[PICKS];
    int n = picks(t, xp, nxp, &ts, p);
    bool eq = false;
    for (int i = 0; i < n; i++) eq = eq || (p[i].n > 0 && p[i].in != 0);
    if (!eq && automatic(t, &ts, &p[n])) n++;
    if (!n) return false;
    int best = -1;
    Found f = {0};
    uint32_t tried = 0;
    for (int round = 0; round < n; round++) {
        int at = -1;
        for (int i = 0; i < n; i++) {
            if (tried >> i & 1) continue;
            if (at < 0 || p[i].est < p[at].est || (p[i].est == p[at].est && !in_order(sc, t, &p[at]) && in_order(sc, t, &p[i]))) at = i;
        }
        tried |= 1u << at;
        bool less = false; /* an index with these conditions and more was tried */
        for (int i = 0; i < n && !less; i++) less = i != at && (tried >> i & 1) && !(p[at].used & ~p[i].used);
        if (less && (best >= 0 || !p[at].ix.k || !colidx_built(t, p[at].ix.k))) continue;
        Found g;
        const bool wide = (p[at].range || p[at].whole) && !p[at].n;
        if (best >= 0 && f.n <= (wide ? 64 : 16)) break;
        if (!find(sc, t, &ts, &p[at], &g)) continue;
        if (p[at].whole && g.n > t->rows.len / 8) continue; /* (rows all over memory: a scan is as fast) */
        if (best >= 0 && g.n >= (wide && !p[best].range && !p[best].whole ? f.n / 8 : f.n)) continue;
        best = at;
        f = g;
    }
    if (best < 0) return false;
    take(sc, t, &ts, &p[best], &f, plan_at);
    return true;
}

/* ---- rows in the order asked for ---- */

typedef struct Order {
    const Expr *e;
    int col, coll;
} Order;

/* Do rows of ix come sorted by o[0..n) where its first `fixed` items have
 * one value? */
static bool sorts(const Table *t, const Index *ix, int fixed, const Order *o, int n) {
    int m = 0, j = fixed;
    while (m < n && j < ix->n && is_item(t, o[m].e, o[m].col, o[m].coll, ix, j)) m++, j++;
    return m == n || (j == ix->n && o[m].col == ROWID); /* (then by rowid, which is unique) */
}

bool scan_order_index(Scan *sc, const Expr *where, const Expr *const *by, int nby, bool now) {
    Table *t = sc->sl->src[0].t;
    if (sc->sl->n != 1 || (sc->narrowed && !sc->picked) || t->rows.len == 0 || t->gen || t->stream || sc->reverse) return false;
    int nxp, n = 0;
    const XPath *xp = xpaths_of(sc->ctx->db, t, &nxp);
    Terms ts;
    find_terms(where, t, nxp > 0, &ts);
    Order *o = arena_alloc(sc->ctx->arena, sizeof *o * (size_t)(nby + 1));
    for (int i = 0; i < nby; i++) {
        Term x;
        if (!own_side(by[i], t, nxp > 0, &x)) return false;
        const int coll = expr_collation(by[i]);
        bool one = false; /* (WHERE gives it one value) */
        for (int j = 0; j < ts.n && !one; j++) {
            const Term *w = &ts.t[j];
            one = w->e && w->how == T_EQ && !w->converts && w->coll == coll && w->col == x.col && (x.col != EXPRESSION || xpath_same(w->e, x.e, 0));
        }
        if (!one) o[n++] = (Order){x.e, x.col, x.col == ROWID ? 0 : coll};
    }
    if (!n) return true;
    if (sc->xp && sorts(t, &(Index){.xp = sc->xp, .n = sc->xp->n}, sc->ix_neq, o, n)) return true;
    Pick best = {0};
    bool have = false;
    Index ix;
    for (size_t i = 0; index_at(t, xp, nxp, i, &ix); i++) {
        if (!sc->narrowed && !declared(t, &ix)) continue; /* (automatic ones are for lookups) */
        const Pick p = pick_of(t, &ts, ix);
        if (ix.xp && ix.xp->where && !p.used) continue;
        if (!p.used && (sc->narrowed || sc->only_used)) continue;
        if (!sorts(t, &ix, p.in >= 0 ? p.in : p.n, o, n)) continue;
        if (!have || p.est < best.est) best = p, have = true;
    }
    if (!have) return false;
    if (now && best.ix.k) colidx_make(t, best.ix.k);
    if (now && best.ix.xp && !xvals_table(sc->ctx->db, t, best.ix.xp)) xvals_table(sc->ctx->db, t, best.ix.xp); /* (as colidx_make) */
    Found f;
    if (!find(sc, t, &ts, &best, &f)) return false;
    const size_t rows = !sc->narrowed ? t->rows.len : sc->ix ? sc->ix_n : sc->end - sc->next;
    if (f.n / 2 > rows + 8) return false;
    if (sc->only_used && f.n > t->rows.len / 8 && !all_exact(&ts, &best)) return false;
    const Db *db = sc->ctx->db;
    const size_t plan_at = db && db->plan ? db->plan->len : 0;
    if (best.used) {
        take(sc, t, &ts, &best, &f, plan_at);
    } else {
        read_index(sc, t, &best.ix, f.pos, f.n, 0);
        note(sc, t, &best.ix, false, " (in ORDER BY order)", plan_at, false);
    }
    return true;
}
