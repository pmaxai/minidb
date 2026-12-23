/* Which index finds the rows of a one-table scan (scan_pick), and which
 * gives them in the order asked for (scan_order_index).
 *
 * An index helps with the conditions on its first columns: equalities on
 * leading ones (one of them may be an IN list), then bounds on the next.
 * Candidates are tried in the order of how many rows SQLite would expect
 * from each; the number of rows an index really has for its conditions is
 * known from two binary searches, so when the first finds many, others get
 * their chance. */
#include "narrow_int.h"

#include <stdlib.h>
#include <string.h>

typedef struct Term {
    const Expr *w;      /* NULL: not usable */
    int col;            /* -1: the rowid */
    enum { T_EQ, T_IN, T_RANGE } how;
    int coll, aff;
    const Expr *eq, *lo, *hi; /* the other sides */
    bool lo_strict, hi_strict;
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

/* A way to find rows. */
typedef struct Pick {
    const TableKey *k;  /* NULL: by rowid */
    int n;              /* its first columns with one value or a list: by terms at[0..n) */
    int in;             /* the one with the list (-1: none) */
    bool range;         /* the next column is bounded: by all bounds on it */
    uint32_t used;      /* the terms */
    int est;            /* 10 * log2 of the rows expected */
    unsigned char at[AND_TERMS];
} Pick;

typedef struct Found {
    const uint32_t *pos; /* NULL: the rows [from, from + n) */
    size_t n, from;
} Found;

enum { ALL = 200 }; /* (SQLite: every table has about 2^20 rows) */

static bool own_side(const Expr *e, const Table *t, Term *x) {
    if (e->kind != EX_COLUMN || e->depth || e->col < -1) return false;
    x->col = e->col == t->ipk ? -1 : e->col;
    x->aff = x->col < 0 ? AFF_INTEGER : e->aff;
    return true;
}

static bool term_of(const Expr *w, const Table *t, Term *x) {
    memset(x, 0, sizeof *x);
    x->coll = w->coll;
    if (w->kind == EX_BETWEEN) {
        if (w->negated || !own_side(w->a, t, x) || !narrow_fixed(w->b) || !narrow_fixed(w->c)) return false;
        x->how = T_RANGE;
        x->lo = w->b;
        x->hi = w->c;
    } else if (w->kind == EX_IN) {
        if (w->negated || (!w->sub && w->nargs < 1) || !own_side(w->a, t, x)) return false;
        for (int i = 0; i < w->nargs; i++) {
            if (!w->args[i]->konst) return false;
        }
        x->how = T_IN;
    } else if (w->kind == EX_BINARY && (w->op == OP_EQ || w->op == OP_IS || (w->op >= OP_LT && w->op <= OP_GE))) {
        const bool first = own_side(w->a, t, x) && narrow_fixed(w->b);
        if (!first && !(own_side(w->b, t, x) && narrow_fixed(w->a))) return false;
        const Expr *k = first ? w->b : w->a;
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
    x->w = w;
    return true;
}

static void find_terms(const Expr *where, const Table *t, Terms *ts) {
    const Expr *w[AND_TERMS];
    ts->n = narrow_terms(where, w, 0);
    ts->all = ts->n < AND_TERMS;
    for (int i = 0; i < ts->n; i++) {
        if (!term_of(w[i], t, &ts->t[i])) ts->t[i].w = NULL;
    }
}

static int cmp_value(const void *a, const void *b) { return value_compare(*(const Value *)a, *(const Value *)b); }

/* The values of x's other side; false: it cannot be used after all. */
static bool make_values(EvalCtx *ctx, const Table *t, Term *x) {
    if (x->ready) return x->w;
    x->ready = true;
    bool ok = true;
    if (x->how == T_EQ) {
        ok = narrow_value(ctx, x->eq, x->aff, &x->v);
        x->none = x->v.type == VT_NULL && x->w->op == OP_EQ;
        x->exact = true;
    } else if (x->how == T_IN) {
        ok = narrow_in_list(ctx, x->w, x->aff, narrow_lookups_max(t), &x->in, &x->nin);
        if (ok) {
            qsort(x->in, (size_t)x->nin, sizeof *x->in, cmp_value);
            int n = 0;
            for (int i = 0; i < x->nin; i++) {
                if (!n || value_compare(x->in[i], x->in[n - 1]) != 0) x->in[n++] = x->in[i];
            }
            x->nin = n;
        }
    } else {
        ok = (!x->lo || narrow_value(ctx, x->lo, x->aff, &x->lov)) && (!x->hi || narrow_value(ctx, x->hi, x->aff, &x->hiv));
        x->none = (x->lo && x->lov.type == VT_NULL) || (x->hi && x->hiv.type == VT_NULL);
        x->exact = narrow_plain_bound(x->lo ? &x->lov : NULL, x->aff) && narrow_plain_bound(x->hi ? &x->hiv : NULL, x->aff);
    }
    if (!ok) x->w = NULL;
    return ok;
}

static int log2x10(uint64_t n) { return n < 2 ? 0 : 10 * (63 - __builtin_clzll(n)); }

/* Rows left of `rows` by bounds: a quarter for each side, less for both. */
static int bounded(int rows, bool both) {
    const int less = rows - (both ? 60 : 20), least = rows - (both ? 2 : 1), r = less < 10 ? 10 : less;
    return r < least ? r : least;
}

/* The term number that fixes column col under coll, else one with a list
 * (*list), else -1. */
static int fixes(const Terms *ts, int col, int coll, bool *list) {
    int in = -1;
    for (int i = 0; i < ts->n; i++) {
        const Term *x = &ts->t[i];
        if (!x->w || x->col != col || x->how == T_RANGE || x->coll != coll) continue;
        if (x->how == T_EQ) {
            *list = false;
            return i;
        }
        if (in < 0) in = i;
    }
    *list = true;
    return in;
}

/* The bounds on column col: a set of terms; *both: a lower and an upper one. */
static uint32_t bounds_on(const Terms *ts, int col, int coll, bool *both) {
    uint32_t set = 0;
    bool lo = false, hi = false;
    for (int i = 0; i < ts->n; i++) {
        const Term *x = &ts->t[i];
        if (!x->w || x->col != col || x->how != T_RANGE || x->coll != coll) continue;
        set |= 1u << i;
        lo = lo || x->lo;
        hi = hi || x->hi;
    }
    *both = lo && hi;
    return set;
}

/* What the conditions do for index k. */
static Pick pick_of(const Table *t, const Terms *ts, const TableKey *k, bool unique) {
    static const unsigned char fan[5] = {33, 32, 30, 28, 27}; /* rows of one key: 10, 9, 8, 7, 6 */
    Pick p = {.k = k, .in = -1};
    int lists = 0;
    for (int j = 0; j < k->n && j < AND_TERMS && !key_coll(t, k, j); j++) {
        if (k->cols[j] < 0 || k->cols[j] == t->ipk) break;
        bool list = false, both;
        const int i = fixes(ts, k->cols[j], 0, &list);
        if (i >= 0 && !(list && p.in >= 0)) {
            if (list) p.in = j, lists = ts->t[i].w->sub ? 46 : log2x10((uint64_t)ts->t[i].w->nargs);
            p.at[p.n++] = (unsigned char)i;
            p.used |= 1u << i;
            continue;
        }
        const uint32_t b = bounds_on(ts, k->cols[j], 0, &both);
        p.used |= b;
        p.range = b != 0;
        p.est = b ? bounded(p.n ? fan[p.n < 5 ? p.n - 1 : 4] : ALL, both) + lists : 0;
        break;
    }
    if (!p.range) p.est = unique && p.n == k->n ? lists : (p.n ? fan[p.n < 5 ? p.n - 1 : 4] : ALL) + lists;
    return p;
}

/* The tightest bounds on column col (false: nothing lies between them). */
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
        if (!tighten(ts, p->used, &q)) return true;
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
    if (!p->k) {
        if (p->in < 0) {
            for (int i = 0; i < ts->n; i++) {
                if ((p->used >> i & 1) && !make_values(ctx, t, &ts->t[i])) return false;
            }
        }
        return find_rowids(sc, t, ts, p, f);
    }
    static const uint32_t none = 0;
    *f = (Found){.pos = &none};
    for (int i = 0; i < ts->n; i++) { /* (none of its rows if one is never true) */
        if ((p->used >> i & 1) && !make_values(ctx, t, &ts->t[i])) return false;
    }
    Value eq[AND_TERMS];
    for (int j = 0; j < p->n; j++) {
        const Term *x = &ts->t[p->at[j]];
        if (x->none) return true;
        if (j != p->in) eq[j] = x->v;
    }
    KeyProbe q = {.eq = eq, .neq = p->n};
    if (!tighten(ts, p->used, &q)) return true;
    if (p->in < 0) return colidx_find(t, p->k, &q, ctx->arena, &f->pos, &f->n);
    const Term *x = &ts->t[p->at[p->in]];
    uint32_t *pos = NULL;
    size_t cap = 0;
    for (int i = 0; i < x->nin; i++) {
        const uint32_t *run;
        size_t m;
        eq[p->in] = x->in[i];
        if (!colidx_find(t, p->k, &q, ctx->arena, &run, &m)) return false;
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

/* EXPLAIN QUERY PLAN's text of p's conditions, as SQLite writes them. */
static const char *conditions(const Table *t, const Terms *ts, const Pick *p, Arena *a) {
    StrBuf sb = {0};
    for (int j = 0; j < p->n; j++) sb_printf(&sb, "%s%s=?", j ? " AND " : "", p->k ? t->cols[p->k->cols[j]].name : "rowid");
    if (p->range) {
        const char *c = p->k ? t->cols[p->k->cols[p->n]].name : "rowid";
        KeyProbe q = {0};
        tighten(ts, p->used, &q);
        if (q.lo) sb_printf(&sb, "%s%s>?", sb.len ? " AND " : "", c);
        if (q.hi) sb_printf(&sb, "%s%s<?", sb.len ? " AND " : "", c);
    }
    const char *s = arena_strndup(a, sb_cstr(&sb), sb.len);
    sb_free(&sb);
    return s;
}

/* The scan reads what p found. */
static void take(Scan *sc, Table *t, const Terms *ts, const Pick *p, const Found *f, size_t plan_at) {
    const bool again = sc->picked; /* (another index instead) */
    uint32_t exact = 0;
    for (int i = 0; i < ts->n; i++) exact |= ts->t[i].exact ? 1u << i : 0;
    sc->narrowed = sc->picked = true;
    sc->exact = ts->all && (p->used & exact) == (1u << ts->n) - 1;
    sc->ix_key = NULL;
    sc->ix_nkey = sc->ix_neq = 0;
    if (f->pos) {
        sc->ix = f->pos;
        sc->ix_n = f->n;
        sc->next = 0;
        if (p->k) sc->ix_key = colidx_key_of(t, p->k, &sc->ix_nkey);
        sc->ix_neq = p->in >= 0 ? p->in : p->n;
    } else {
        sc->ix = NULL;
        sc->ix_n = 0;
        sc->next = f->from;
        sc->end = f->from + f->n;
    }
    Db *db = sc->ctx->db;
    if (!db || !db->plan) return;
    const char **note = db->plan->items;
    if (again && sc->note_at < db->plan->len) { /* (its note goes) */
        plan_at = sc->note_at;
        db->plan->len--;
        memmove(note + plan_at, note + plan_at + 1, sizeof *note * (db->plan->len - plan_at));
    }
    const size_t n = db->plan->len; /* (notes from plan_at on are of subqueries that gave values: they go after this one) */
    char ix[160] = "INTEGER PRIMARY KEY";
    if (p->k) colidx_describe_key(t, p->k, ix, sizeof ix);
    plan_note(db, "SEARCH %s USING %s (%s)%s", sc->sl->src[0].name, ix, conditions(t, ts, p, sc->ctx->arena), p->in >= 0 ? " FOR IN-LIST" : "");
    sc->note_at = SIZE_MAX;
    if (db->plan->len != n + 1) return; /* (it is there already: a subquery run again) */
    note = db->plan->items;
    const char *last = note[n];
    memmove(note + plan_at + 1, note + plan_at, sizeof *note * (n - plan_at));
    note[plan_at] = last;
    sc->note_at = plan_at;
}

/* t's index number i (keys, others, automatic ones); NULL after the last. */
static const TableKey *key_at(const Table *t, size_t i) {
    if (i < t->keys.len) return &t->keys.items[i];
    if ((i -= t->keys.len) < t->indexes.len) return &t->indexes.items[i];
    i -= t->indexes.len;
    return i < __atomic_load_n(&t->auto_keys.len, __ATOMIC_ACQUIRE) ? &t->auto_keys.items[i] : NULL;
}

enum { PICKS = 32 };

static int picks(const Table *t, const Terms *ts, Pick *out) {
    int n = 0;
    const TableKey *k;
    for (size_t i = 0; n < PICKS - 1 && (k = key_at(t, i)); i++) {
        Pick p = pick_of(t, ts, k, i < t->keys.len);
        if (p.used && (p.n || i < t->keys.len + t->indexes.len)) out[n++] = p; /* (bounds alone: no automatic index, as SQLite) */
    }
    bool list, both;
    const int in = fixes(ts, -1, 0, &list);
    const uint32_t b = bounds_on(ts, -1, 0, &both);
    if (in >= 0 && list) {
        out[n++] = (Pick){.n = 1, .in = 0, .used = 1u << in, .at = {(unsigned char)in}, .est = ts->t[in].w->sub ? 46 : log2x10((uint64_t)ts->t[in].w->nargs)};
    } else if (b) {
        out[n++] = (Pick){.in = -1, .range = true, .used = b, .est = bounded(ALL, both)};
    }
    return n;
}

/* A correlated subquery runs once per outer row: an automatic index (sorted
 * the second time it is wanted) beats a scan each. */
static bool automatic(Table *t, const Terms *ts, Pick *p) {
    if (t->auto_index || t->rows.len < 256) return false;
    for (int i = 0; i < ts->n; i++) {
        const Term *x = &ts->t[i];
        if (!x->w || x->how != T_EQ || x->col < 0 || x->coll || x->eq->konst) continue;
        colidx_auto_add(t, x->col);
        const TableKey *k = colidx_key_for(t, x->col);
        if (!k) return false;
        *p = pick_of(t, ts, k, false);
        return p->n > 0;
    }
    return false;
}

/* The first ORDER BY term is the column that p's index is sorted by after
 * those with one value (by its name: only a hint). */
static bool in_order(const Scan *sc, const Table *t, const Pick *p) {
    const Select *q = sc->ctx->sel;
    if (!q || q->from != sc->items || !q->norder || !p->k || p->n >= p->k->n || p->k->cols[p->n] < 0) return false;
    const Expr *e = q->order[0].e;
    return e->kind == EX_COLUMN && e->name && table_find_column(t, e->name) == p->k->cols[p->n];
}

bool scan_pick(Scan *sc, Table *t, const Expr *where) {
    if (!where) return false;
    Terms ts;
    find_terms(where, t, &ts);
    Db *db = sc->ctx->db;
    const size_t plan_at = db && db->plan ? db->plan->len : 0;
    Pick p[PICKS];
    int n = picks(t, &ts, p);
    bool eq = false;
    for (int i = 0; i < n; i++) eq = eq || (p[i].n > 0 && p[i].in != 0);
    if (!eq && n < PICKS && automatic(t, &ts, &p[n])) n++;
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
        if (less && (best >= 0 || !p[at].k || !colidx_built(t, p[at].k))) continue;
        Found g;
        const bool range = p[at].range && !p[at].n;
        if (best >= 0 && f.n <= (range ? 64 : 16)) break;
        if (!find(sc, t, &ts, &p[at], &g)) continue;
        if (best >= 0 && g.n >= (range && !p[best].range ? f.n / 8 : f.n)) continue;
        best = at;
        f = g;
    }
    if (best < 0) return false;
    take(sc, t, &ts, &p[best], &f, plan_at);
    return true;
}

bool scan_order_index(Scan *sc, const Expr *where, const int *cols, int n, bool now) {
    Table *t = sc->sl->src[0].t;
    if (sc->sl->n != 1 || n < 1 || (sc->narrowed && !sc->picked) || t->rows.len == 0 || t->gen || t->stream) return false;
    Terms ts;
    find_terms(where, t, &ts);
    const TableKey *k;
    int best = -1;
    Pick p[PICKS];
    int np = 0;
    for (size_t i = 0; np < PICKS && (k = key_at(t, i)); i++) {
        if (i >= t->keys.len + t->indexes.len && !sc->narrowed) break; /* (automatic ones are for lookups) */
        Pick x = pick_of(t, &ts, k, i < t->keys.len);
        const int fixed = x.in >= 0 ? x.in : x.n;
        int m = 0, j = fixed;
        while (m < n && j < k->n && !key_coll(t, k, j) && cols[m] == k->cols[j] && cols[m] != t->ipk) m++, j++;
        if (m < n && j == k->n && (cols[m] == -1 || cols[m] == t->ipk)) m = n; /* (then by rowid, which is unique) */
        if (m < n) continue;
        if (best < 0 || x.est < p[best].est) best = np;
        p[np++] = x;
    }
    if (best < 0) return false;
    Pick *b = &p[best];
    if (now) colidx_make(t, b->k);
    Found f;
    if (!b->used) {
        if (sc->narrowed) return false;
        if (!colidx_find(t, b->k, &(KeyProbe){0}, sc->ctx->arena, &f.pos, &f.n)) return false;
        sc->ix = f.pos;
        sc->ix_n = f.n;
        sc->ix_key = colidx_key_of(t, b->k, &sc->ix_nkey);
        sc->ix_neq = 0;
        sc->narrowed = true;
        sc->order_col = b->k->cols[0];
        sc->order_key = b->k;
        return true;
    }
    if (!find(sc, t, &ts, b, &f)) return false;
    const size_t have = !sc->narrowed ? t->rows.len : sc->ix ? sc->ix_n : sc->end - sc->next;
    if (f.n / 2 > have + 8) return false;
    const Db *db = sc->ctx->db;
    take(sc, t, &ts, b, &f, db && db->plan ? db->plan->len : 0);
    return true;
}
