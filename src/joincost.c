/* Loop order and estimated rows of joins, as SQLite's planner sees them
 * without statistics (access_plan_order in exec_int.h): every way to loop over a table with its
 * setup cost, cost per start and rows, then the cheapest order of the
 * tables, sorting for GROUP BY, DISTINCT or ORDER BY included. Costs and
 * rows are logarithms, 10 * log2(x) in integers ("L"): ties fall as there. */
#include "aggregate.h"
#include "exec_int.h"
#include "hashjoin.h"

#include <stdint.h>
#include <string.h>

enum {
    N_ROWS = 200,       /* L: every table has about 2^20 rows */
    N_LOG = 43,         /* L: log2 of that */
    ZERO = 1000,        /* Table.expected: L + this */
    MOST = 320,         /* L: no query is thought to give more */
    TERMS = 40, LOOPS = 48, WANTED = 8, KEEP = 12,
    PLANNED = 8         /* tables in the search */
};

/* L of x, from its leading four bits. */
static int lest(uint64_t x) {
    static const unsigned char part[8] = {0, 2, 3, 5, 6, 7, 8, 9}; /* 10 * log2(1 + i / 8) */
    if (x < 2) return 0;
    const int top = 63 - __builtin_clzll(x);
    return 10 * top + part[(top >= 3 ? x >> (top - 3) : x << (3 - top)) & 7];
}

/* L of the sum: a + round(10 * log2(1 + 2^(-(a - b) / 10))) for a >= b. */
static int lsum(int a, int b) {
    static const unsigned char more[32] = {10, 10, 9, 9, 8, 8, 7, 7, 7, 6, 6, 6, 5, 5, 5, 4, 4, 4, 4, 3, 3, 3, 3, 3, 3, 2, 2, 2, 2, 2, 2, 2};
    if (a < b) {
        const int t = a;
        a = b;
        b = t;
    }
    return a - b < 32 ? a + more[a - b] : a - b < 50 ? a + 1 : a;
}

/* L of log2(x), x given as L. */
static int llog(int x) { return x <= 10 ? 0 : lest((uint64_t)x) - 33; }

static int most(int a, int b) { return a > b ? a : b; }

short expected_rows(uint64_t n) { return (short)(ZERO + lest(n)); }

short expected_sum(short a, short b) { return a && b ? (short)(ZERO + lsum(a - ZERO, b - ZERO)) : 0; }

short expected_limit(short e, const Expr *limit) {
    while (limit && limit->kind == EX_UNARY && limit->op == OP_POS) limit = limit->a;
    if (!e || !limit || limit->kind != EX_LITERAL || limit->bound || limit->lit.type != VT_INT || limit->lit.u.i <= 0) return e;
    const short n = expected_rows((uint64_t)limit->lit.u.i);
    return n < e ? n : e;
}

/* ---- conditions ---- */

/* A way to find rows by a condition: column = key and the like. */
typedef struct Handle {
    int src, col;   /* the column (the table's number of columns: its rowid) */
    enum { H_NONE, H_ABOVE, H_BELOW, H_BETWEEN, H_EQ, H_IN } how;
    uint32_t need;  /* the tables the other side names */
    bool index;     /* a declared index could look it up (its collation, no conversion of the column) */
    int coll;       /* of the comparison */
    bool autos;     /* an automatic one */
    int many;       /* IN: L of the number of values */
} Handle;

typedef struct Term {
    const Expr *w;
    Handle h[2];
    uint32_t reads; /* the tables it names (a LEFT JOIN's ON: also that table) */
    int outer;      /* from the ON of this LEFT JOIN item (0: a condition on the result) */
    int lowers;     /* L: the rows by so much, when no loop uses it */
    bool eq, small; /* = with a column on a side; with a constant from -1 to 1 (thought to hold for more rows) */
    bool derived;   /* follows from others (access_derive) */
} Term;

typedef enum { BY_NOTHING, BY_ROWID, BY_INDEX, BY_ONE_ROW } LoopOrder;

typedef struct Loop {
    int src;
    uint32_t need;         /* tables placed before it */
    uint64_t terms;        /* conditions it finds rows by */
    int setup, run, out;   /* L */
    bool autos;            /* an automatic index */
    bool finds, ranges;    /* by = or IN; by < … */
    LoopOrder order;
    const TableKey *key;   /* an index; BY_INDEX: its first neq columns are fixed */
    int neq;
    bool unique;           /* key allows no two rows alike */
} Loop;

typedef struct Wanted {
    const Expr *e[WANTED];
    bool desc[WANTED];
    uint32_t reads[WANTED];
    int n;
    bool any;   /* GROUP BY, DISTINCT: the terms in any order */
    bool group; /* … each in any direction */
    int limit;  /* L of ORDER BY's constant LIMIT, or -1 */
} Wanted;

typedef struct Path {
    uint32_t placed;
    int cost, unsorted, rows;
    int sorted; /* leading wanted terms the rows come sorted by; -1: all so far, the rest is open */
    bool turned; /* … if the outermost table is walked backwards */
    unsigned char loop[PLANNED];
} Path;

typedef struct Plan {
    const Scan *sc;
    int n;
    Term t[TERMS];
    int nt;
    Loop l[LOOPS];
    int nl;
    Wanted want;
    int rows[PLANNED]; /* L: the rows of each table (a stored subquery's by what it does, all others N_ROWS) */
    bool raw;          /* conditions that no loop uses drop no rows */
    bool own;          /* the order of the rows does not show: no need to follow each of SQLite's guesses */
} Plan;

/* The tables whose columns e names; with a subquery that is not bound yet
 * or reads too much to have it listed (Select.outer), all. */
static uint32_t reads(const SourceList *sl, const Expr *e) {
    if (!e || e->konst) return 0;
    if (e->kind == EX_COLUMN) {
        const int s = e->depth ? -1 : access_src_of_col(sl, e->col);
        return s < 0 ? 0 : 1u << s;
    }
    if (e->kind == EX_MATCH && e->a && e->b && e->b->konst) return reads(sl, e->a);
    if ((e->sub && (!e->sub->ran || e->sub->no_memo)) || e->win || e->kind == EX_MATCH || e->kind == EX_FTS_AUX) return UINT32_MAX;
    uint32_t r = reads(sl, e->a) | reads(sl, e->b) | reads(sl, e->c);
    for (int i = 0; e->sub && i < e->sub->nouter; i++) r |= reads(sl, e->sub->outer[i]);
    for (int i = 0; i < e->nargs; i++) r |= reads(sl, e->args[i]);
    return r;
}

uint32_t access_reads(const SourceList *sl, const Expr *e) { return reads(sl, e); }

/* The column of source s that e is (its number of columns: the rowid), or -1. */
static int column(const SourceList *sl, int s, const Expr *e) {
    const int c = access_level_col(sl, s, e);
    return c >= 0 && c == sl->src[s].t->ipk ? sl->src[s].t->ncols : c;
}

/* A lookup's key: evaluated for each round, so without subqueries. */
static bool has_sub(const Expr *e) {
    if (!e) return false;
    if (e->sub || has_sub(e->a) || has_sub(e->b) || has_sub(e->c)) return true;
    for (int i = 0; i < e->nargs; i++) {
        if (has_sub(e->args[i])) return true;
    }
    return false;
}

/* e, a side of w, as the column looked up by the other side(s), which read need. */
static void add_handle(const Plan *p, Term *t, Handle *h, const Expr *e, int how, uint32_t need, bool conv) {
    const SourceList *sl = p->sc->sl;
    if (e->kind != EX_COLUMN || e->depth) return;
    const int s = access_src_of_col(sl, e->col);
    if (s < 0 || (need >> s & 1) || (p->sc->fills[s] ? t->outer != s : t->outer)) return;
    const int c = column(sl, s, e);
    const bool rowid = c == sl->src[s].t->ncols;
    *h = (Handle){.src = s, .col = c, .how = how, .need = need, .index = rowid || (!conv && (p->n == 1 || !t->w->coll)), .coll = t->w->coll, .autos = how == H_EQ && !rowid && !conv && !t->derived};
}

static void find_handles(const Plan *p, Term *t) {
    const SourceList *sl = p->sc->sl;
    const Expr *w = t->w;
    if (w->kind == EX_BINARY && (w->op == OP_EQ || (w->op >= OP_LT && w->op <= OP_GE))) {
        if (has_sub(w->a) || has_sub(w->b)) return;
        const uint32_t ra = reads(sl, w->a), rb = reads(sl, w->b);
        const bool less = w->op == OP_LT || w->op == OP_LE;
        add_handle(p, t, &t->h[0], w->a, w->op == OP_EQ ? H_EQ : less ? H_BELOW : H_ABOVE, rb, w->a->kind == EX_COLUMN && access_conv_col(w->a->aff, w->b));
        add_handle(p, t, &t->h[1], w->b, w->op == OP_EQ ? H_EQ : less ? H_ABOVE : H_BELOW, ra, w->b->kind == EX_COLUMN && access_conv_col(w->b->aff, w->a));
    } else if (w->kind == EX_BETWEEN && !w->negated && !w->rown && !has_sub(w)) {
        add_handle(p, t, &t->h[0], w->a, H_BETWEEN, reads(sl, w->b) | reads(sl, w->c), false);
    } else if (w->kind == EX_IN && !w->negated && !w->rown && !(w->sub && w->sub->correlated)) {
        for (int i = 0; i < w->nargs; i++) {
            if (!w->args[i]->konst) return;
        }
        add_handle(p, t, &t->h[0], w->a, H_IN, 0, false);
        t->h[0].many = w->sub ? 46 : lest((uint64_t)w->nargs);
    }
}

/* Does the order of the rows show in e, a result column of a query without
 * GROUP BY? Not in counts, sums and the like. */
static bool order_shows(const Expr *e) {
    if (!e || e->konst) return false;
    if (e->kind == EX_COLUMN) return e->depth == 0;
    if (e->kind == EX_FUNC && !e->win && aggregate_kind(e) != AGG_NONE) {
        const AggKind k = aggregate_kind(e);
        return !(k == AGG_COUNT_STAR || k == AGG_COUNT || k == AGG_MIN || k == AGG_MAX || k == AGG_SUM || k == AGG_AVG || k == AGG_TOTAL);
    }
    if (e->win || e->sub || order_shows(e->a) || order_shows(e->b) || order_shows(e->c)) return true;
    for (int i = 0; i < e->nargs; i++) {
        if (order_shows(e->args[i])) return true;
    }
    return false;
}

/* L: how much a condition that no loop uses is thought to lower the number
 * of rows: a little, for each byte of a LIKE or GLOB pattern that stands
 * for itself (a [class] counts as one) to three quarters. */
static int lowers(const Expr *w) {
    if (w->kind != EX_LIKE || w->negated || w->b->kind != EX_LITERAL || w->b->lit.type != VT_TEXT) return 1;
    const char *s = w->b->lit.u.s;
    const uint32_t n = w->b->lit.n;
    int by = 1;
    for (uint32_t i = 0; i < n; i++) {
        if (w->glob ? s[i] == '*' || s[i] == '?' : s[i] == '%' || s[i] == '_') continue;
        if (w->glob && s[i] == '[') {
            while (i + 1 < n && s[i] != ']') i++;
        }
        by += 2;
    }
    return by;
}

static void add_terms(Plan *p, const Expr *w, int outer, bool derived) {
    if (!w) return;
    if (w->kind == EX_BINARY && w->op == OP_AND) {
        add_terms(p, w->a, outer, derived);
        add_terms(p, w->b, outer, derived);
        return;
    }
    if (p->nt == TERMS || w->konst) return;
    Term *t = &p->t[p->nt++];
    *t = (Term){.w = w, .reads = reads(p->sc->sl, w) | (outer ? 1u << outer : 0), .outer = outer, .derived = derived, .lowers = p->own ? 1 : lowers(w)};
    if (w->kind == EX_BINARY && w->op == OP_EQ && ((w->a->kind == EX_COLUMN && !w->a->depth) || (w->b->kind == EX_COLUMN && !w->b->depth))) {
        const Expr *k = w->b->konst ? w->b : w->a;
        t->eq = true;
        t->small = k->kind == EX_LITERAL && k->lit.type == VT_INT && k->lit.u.i >= -1 && k->lit.u.i <= 1;
    }
    find_handles(p, t);
}

/* May the condition find rows of source s? */
static bool for_source(const Plan *p, const Term *t, int s) {
    return (t->reads >> s & 1) && (p->sc->fills[s] ? t->outer == s : !t->outer);
}

/* How t finds rows of source s by column c and an index on it, or NULL. */
static const Handle *handle(const Term *t, int s, int c) {
    for (int x = 0; x < 2; x++) {
        const Handle *h = &t->h[x];
        if (h->how && h->src == s && h->col == c && h->index) return h;
    }
    return NULL;
}

/* ---- the loops of one table ---- */

/* Whether b need not be looked at where a is there. */
static bool beats(const Plan *p, const Loop *a, const Loop *b) {
    if (a->need & ~b->need) return false;
    if (b->autos && a->finds) return true;
    if (a->setup > b->setup || a->run > b->run || a->out > b->out) return false;
    return !p->want.n || a->order == BY_ONE_ROW || b->order == BY_NOTHING || (a->order == b->order && a->key == b->key && a->neq == b->neq);
}

/* Rows out: each condition on what is there by then drops some, an equality
 * leaves a quarter of the table at most. */
static void add_loop(Plan *p, Loop l) {
    const uint32_t there = l.need | 1u << l.src;
    int drop = 0;
    for (int i = 0; i < p->nt && !l.autos && !p->raw; i++) {
        const Term *t = &p->t[i];
        if (t->derived || !(t->reads >> l.src & 1) || (t->reads & ~there) || (l.terms >> i & 1)) continue;
        l.out -= t->lowers;
        if (t->eq && drop < (t->small ? 10 : 20)) drop = t->small ? 10 : 20;
    }
    if (l.out > p->rows[l.src] - drop && !l.autos) l.out = p->rows[l.src] - drop;
    int kept = p->nl;
    while (kept > 0 && p->l[kept - 1].src == l.src) kept--;
    for (int i = kept; i < p->nl; i++) {
        if (beats(p, &p->l[i], &l)) return;
    }
    for (int i = kept; i < p->nl; i++) {
        if (!beats(p, &l, &p->l[i])) p->l[kept++] = p->l[i];
    }
    p->nl = kept;
    if (p->nl < LOOPS) p->l[p->nl++] = l;
}

/* How wide a column is thought to be (an integer: 1). */
static int width(const Column *c) {
    if (c->aff != AFF_TEXT && c->aff != AFF_NONE) return 1;
    if (!*c->decl_type) return 1;
    for (const char *s = c->decl_type; *s; s++) {
        if (*s < '0' || *s > '9') continue;
        long v = 0;
        for (; *s >= '0' && *s <= '9' && v < 100000; s++) v = v * 10 + (*s - '0');
        return v / 4 + 1 > 255 ? 255 : (int)(v / 4 + 1);
    }
    for (const char *s = c->decl_type; *s; s++) {
        if ((s[0] | 32) == 'c' && (s[1] | 32) == 'h') return 1; /* (CHAR without a size) */
    }
    return 5;
}

static int bounded(int rows, int how) { /* a range: a quarter for each side, another for both */
    const int less = rows - (how == H_BETWEEN ? 60 : 20), least = rows - (how == H_BETWEEN ? 2 : 1);
    const int r = less < 10 ? 10 : less;
    return r < least ? r : least;
}

/* The loops over index l.key (or the rowids: NULL) from its column number
 * l.neq on, l's columns before it fixed. at: L-cost of an entry, many: of
 * the IN lists so far. */
static void index_loops(Plan *p, Loop l, bool covers, int at, int many) {
    const TableKey *k = l.key;
    const Table *t = p->sc->sl->src[l.src].t;
    const int nkey = k ? k->n : 1, c = k ? (k->cols[l.neq] == t->ipk ? t->ncols : k->cols[l.neq]) : t->ncols;
    static const unsigned char fan[5] = {33, 32, 30, 28, 27}; /* rows of one key: 10, 9, 8, 7, 6 */
    const int found = l.out;
    if (k && p->n > 1 && key_coll(t, k, l.neq)) return; /* (looked up in BINARY order; one table: only the order counts) */
    for (int i = 0; i < p->nt; i++) {
        const Handle *h = l.terms >> i & 1 ? NULL : handle(&p->t[i], l.src, c);
        if (!h || (k && h->coll != key_coll(t, k, l.neq))) continue;
        const bool range = h->how < H_EQ;
        const int in = h->how == H_IN ? h->many : 0;
        Loop m = l;
        m.need |= h->need;
        m.terms |= 1ull << i;
        if (range) {
            m.ranges = true;
            int both = h->how;
            for (int j = i + 1; j < p->nt && both != H_BETWEEN; j++) { /* the other side */
                const Handle *o = handle(&p->t[j], l.src, c);
                if (!o || o->how >= H_EQ || (o->how | both) != H_BETWEEN || (k && o->coll != h->coll)) continue;
                m.need |= o->need;
                m.terms |= 1ull << j;
                both = H_BETWEEN;
            }
            m.out = bounded(found, both);
        } else {
            m.finds = true;
            m.neq++;
            const bool whole = m.neq == nkey && (!k || l.unique);
            m.out = whole ? 0 : m.neq <= 5 ? fan[m.neq - 1] : 23;
            if (whole && !in && !many) m.order = BY_ONE_ROW;
        }
        const int rows = m.out;
        m.run = lsum(N_LOG, rows + (k ? 1 + at : 16)); /* (the table's own rows are wider than its search needs) */
        if (k && !covers) m.run = lsum(m.run, rows + 16);
        m.run += in + many;
        m.out += in + many;
        add_loop(p, m);
        if (k && !range && m.neq < k->n) {
            m.out = rows;
            m.order = BY_INDEX;
            index_loops(p, m, covers, at, many + in);
        }
    }
}

static bool covered(const Source *s, const TableKey *k) {
    const Table *t = s->t;
    for (int c = 0; c < t->ncols; c++) {
        bool in = !s->used || !s->used[c] || c == t->ipk;
        for (int j = 0; j < k->n && !in; j++) in = k->cols[j] == c;
        if (!in) return false;
    }
    return true;
}

/* Does index k of source s hold every column of s that e reads? */
static bool in_index(const SourceList *sl, int s, const TableKey *k, const Expr *e) {
    if (!e) return true;
    if (e->sub || e->win) return false;
    const int c = access_level_col(sl, s, e);
    if (c >= 0) {
        if (c == sl->src[s].t->ipk || c == sl->src[s].t->ncols) return true;
        for (int j = 0; j < k->n; j++) {
            if (k->cols[j] == c) return true;
        }
        return false;
    }
    if (!in_index(sl, s, k, e->a) || !in_index(sl, s, k, e->b) || !in_index(sl, s, k, e->c)) return false;
    for (int i = 0; i < e->nargs; i++) {
        if (!in_index(sl, s, k, e->args[i])) return false;
    }
    return true;
}

/* L of reading the table's rows while index k is walked: the equalities
 * among the first conditions that need nothing else of the row (also those
 * on other tables) spare some. */
static int walk_rows(const Plan *p, int s, const TableKey *k) {
    int n = N_ROWS + 16;
    for (int i = 0; i < p->nt && !p->t[i].derived && in_index(p->sc->sl, s, k, p->t[i].w); i++) {
        if (p->t[i].eq) n -= 20;
    }
    return n;
}

/* The column of source s that the wanted term i is, in whatever collation. */
static int wanted_column(const Plan *p, int s, int i) {
    const Expr *e = p->want.e[i];
    while (e->kind == EX_COLLATE) e = e->a;
    return column(p->sc->sl, s, e);
}

/* May walking the index help with what is sorted by? SQLite tries it where
 * any of its columns, or the rowid, is among that. */
static bool gives_order(const Plan *p, int s, const TableKey *k) {
    for (int i = 0; i < p->want.n; i++) {
        const int c = wanted_column(p, s, i);
        if (c == p->sc->sl->src[s].t->ncols) return true;
        for (int j = 0; j < k->n && c >= 0; j++) {
            if (c == k->cols[j]) return true;
        }
    }
    return false;
}

/* A subquery in FROM that SQLite folds into the query (then its table's
 * loops count) rather than storing its rows. */
static bool folded(const Select *q) {
    return !q->distinct && !q->ngroup && !q->limit && !q->compound && !q->having && !q->nvalues && q->nfrom == 1;
}

/* The table's index number i: the unique ones, then the others. */
#define KEY_AT(t, i) ((i) < (t)->keys.len ? &(t)->keys.items[i] : &(t)->indexes.items[(i) - (t)->keys.len])

static void source_loops(Plan *p, int s) {
    const Scan *sc = p->sc;
    const Source *src = &sc->sl->src[s];
    const Table *t = src->t;
    const FromItem *it = &sc->items[s];
    const uint32_t before = sc->fills[s] || (it->join == JOIN_CROSS && !it->comma && s) ? (1u << s) - 1 : 0;
    const bool stored = t->auto_index && !(it->sub && folded(it->sub));
    const int rows = p->rows[s], halves = llog(rows);
    int wide = t->ipk < 0;
    for (int c = 0; c < t->ncols; c++) wide += width(&t->cols[c]);
    wide = lest((uint64_t)wide * 4);
    if (t->fts) { /* (fts5's own estimates: 25 rows whatever is asked) */
        add_loop(p, (Loop){.src = s, .need = before, .run = 199, .out = 46, .order = BY_ROWID});
        for (int i = 0; i < p->nt; i++) {
            const Term *x = &p->t[i];
            const bool match = x->w->kind == EX_MATCH && for_source(p, x, s) && x->reads == 1u << s;
            const Handle *h = handle(x, s, t->ncols);
            if (match) add_loop(p, (Loop){.src = s, .need = before, .terms = 1ull << i, .run = 100, .out = 46, .finds = true, .order = BY_ROWID});
            else if (h && h->how == H_EQ) add_loop(p, (Loop){.src = s, .need = before | h->need, .terms = 1ull << i, .run = 33, .finds = true, .order = BY_ONE_ROW});
        }
        return;
    }
    bool tied = false;
    for (int i = 0; i < p->nt && !it->indexed_by; i++) {
        for (int x = 0; x < 2; x++) {
            const Handle *h = &p->t[i].h[x];
            if (!h->autos || h->src != s) continue;
            add_loop(p, (Loop){.src = s, .need = before | h->need, .terms = 1ull << i, .setup = most(halves + rows + (stored ? -25 : 28), 0),
                               .run = lsum(halves, 43), .out = 43, .autos = true});
            tied = true;
            break;
        }
    }
    for (int i = 0; i < p->nt && !tied; i++) { /* (no lookup in SQLite, but a hash table here, hashjoin.h: before scanning again and again) */
        const Term *x = &p->t[i];
        for (int side = 0; side < 2 && x->w->kind == EX_BINARY && x->w->op == OP_EQ && !x->derived && for_source(p, x, s); side++) {
            const Expr *own = side ? x->w->b : x->w->a, *key = side ? x->w->a : x->w->b;
            const uint32_t need = reads(sc->sl, key);
            if (reads(sc->sl, own) != 1u << s || !need || (need >> s & 1) || !join_hash_usable(own, key)) continue;
            add_loop(p, (Loop){.src = s, .need = before | need, .terms = 1ull << i, .setup = 2 * N_ROWS + 5, .run = lsum(halves, 43), .out = 43, .autos = true});
        }
    }
    add_loop(p, (Loop){.src = s, .need = before, .run = rows + 16, .out = rows, .order = BY_ROWID});
    index_loops(p, (Loop){.src = s, .need = before, .out = N_ROWS, .order = BY_ROWID}, true, 0, 0);
    if (t->auto_index) return;
    const size_t nk = t->keys.len, all = nk + t->indexes.len;
    uint64_t last = UINT64_MAX;
    for (size_t left = all, at_last = all; left--;) { /* (SQLite looks at the newest first: ties) */
        size_t hit = all;
        for (size_t i = 0; i < all; i++) {
            const uint64_t q = KEY_AT(t, i)->seq;
            if ((q < last || (q == last && i < at_last)) && (hit == all || q >= KEY_AT(t, hit)->seq)) hit = i;
        }
        const TableKey *k = KEY_AT(t, hit);
        const bool unique = hit < nk;
        last = k->seq;
        at_last = hit;
        int kw = 1;
        for (int j = 0; j < k->n; j++) kw += k->cols[j] >= 0 ? width(&t->cols[k->cols[j]]) : 1;
        kw = lest((uint64_t)kw * 4);
        const bool covers = covered(src, k);
        const int at = 15 * kw / (wide ? wide : 1);
        if ((covers && kw < wide) || gives_order(p, s, k)) {
            const int walk = N_ROWS + 1 + at;
            add_loop(p, (Loop){.src = s, .need = before, .run = covers ? walk : lsum(walk, walk_rows(p, s, k)), .out = N_ROWS, .order = BY_INDEX, .key = k, .unique = unique});
        }
        index_loops(p, (Loop){.src = s, .need = before, .out = N_ROWS, .order = BY_INDEX, .key = k, .unique = unique}, covers, at, 0);
    }
}

/* ---- the order rows come in ---- */

/* Loop l finds rows by an IN list on column c of its table: its values in
 * turn, not one. */
static bool listed(const Plan *p, const Loop *l, int c) {
    for (int i = 0; i < p->nt; i++) {
        const Handle *h = l->terms >> i & 1 ? handle(&p->t[i], l->src, c) : NULL;
        if (h) return h->how == H_IN;
    }
    return false;
}

/* WHERE lets the wanted term i, a column of source s, have one value only. */
static bool one_value(const Plan *p, int s, int i, uint32_t before) {
    const int c = wanted_column(p, s, i);
    for (int j = 0; j < 2 * p->nt && c >= 0; j++) {
        const Handle *h = &p->t[j / 2].h[j % 2];
        if (h->how == H_EQ && h->src == s && h->col == c && !(h->need & ~before) && h->coll == expr_collation(p->want.e[i])) return true;
    }
    return false;
}

/* How many leading wanted terms the loops at[0..n) give in order (-1: all
 * so far, and what later loops add decides); *back: with the first table
 * walked backwards. each: as far as the rows of one value of an IN list go. */
static int sorted_by(const Plan *p, const unsigned char *at, int n, bool each, bool *back) {
    const Wanted *w = &p->want;
    const uint32_t all = (1u << w->n) - 1;
    uint32_t sat = 0, before = 0, fixed = 0;
    bool distinct = true; /* no two rows so far alike in the terms so far */
    for (int L = 0; L < n && distinct && sat != all; L++) {
        const Loop *l = &p->l[at[L]];
        const Table *t = p->sc->sl->src[l->src].t;
        for (int i = 0; i < w->n; i++) { /* equal to what is fixed by now */
            if (one_value(p, l->src, i, before) || (each && listed(p, l, wanted_column(p, l->src, i)))) sat |= 1u << i;
        }
        if (l->order == BY_NOTHING) return 0;
        if (l->order != BY_ONE_ROW) {
            const int nkey = l->order == BY_INDEX ? l->key->n : 0;
            bool unique = nkey && l->unique, by_rowid = false;
            int turned = -1; /* walked backwards? */
            for (int j = 0; j <= nkey; j++) {
                const int c = j == nkey || l->key->cols[j] == t->ipk ? t->ncols : l->key->cols[j];
                if (l->order == BY_INDEX && j < l->neq && (each || !listed(p, l, c))) continue; /* (one value) */
                if (c < t->ncols && !t->cols[c].not_null) unique = false;
                int hit = -1;
                for (int i = 0; i < w->n && hit < 0; i++) {
                    if (sat >> i & 1) continue;
                    if (wanted_column(p, l->src, i) == c && (c == t->ncols || j == nkey || key_coll(t, l->key, j) == expr_collation(w->e[i]))) hit = i;
                    else if (!w->any) break;
                }
                if (hit >= 0 && !w->group) {
                    const bool back = w->desc[hit] != (j < nkey && l->key->desc && l->key->desc[j]);
                    if (turned >= 0 && turned != back) hit = -1;
                    else turned = back;
                }
                if (hit < 0) {
                    if (j == 0 || j < nkey) unique = false;
                    break;
                }
                sat |= 1u << hit;
                if (c == t->ncols) by_rowid = true;
            }
            if (L == 0) *back = turned == 1;
            distinct = unique || by_rowid;
        }
        before |= 1u << l->src;
        if (!distinct) break;
        fixed |= 1u << l->src;
        for (int i = 0; i < w->n; i++) {
            if (w->reads[i] && !(w->reads[i] & ~fixed)) sat |= 1u << i;
        }
    }
    if (sat == all) return w->n;
    if (distinct) return -1;
    int lead = w->n - 1;
    while (lead > 0 && (~sat & ((1u << lead) - 1))) lead--;
    return lead;
}

static int sort_cost(const Wanted *w, int rows, int sorted) {
    int c = rows + 10;
    if (sorted > 0) c += lest((uint64_t)((w->n - sorted) * 100 / w->n)) - 66;
    if (w->limit >= 0) {
        c += sorted ? 16 : 10;
        if (w->limit < rows) rows = w->limit;
    } else if (w->any && !w->group && rows > 10) {
        rows -= 10;
    }
    return c + llog(rows);
}

/* ---- the search ---- */

/* The cheapest order of all tables: the best few partial ones are carried
 * from level to level. rows: L of the result's rows for the cost of
 * sorting it (-1: nothing is to be sorted). */
static bool search(const Plan *p, int rows, int again, Path *best) {
    Path from[KEEP], to[KEEP];
    int nfrom = 1;
    from[0] = (Path){.rows = again, .sorted = rows >= 0 ? -1 : 0};
    const int keep = p->n == 2 ? 5 : KEEP, nwant = rows >= 0 ? p->want.n : 0;
    for (int L = 0; L < p->n; L++) {
        int nto = 0, worst = 0;
        for (int f = 0; f < nfrom; f++) {
            for (int i = 0; i < p->nl; i++) {
                const Loop *l = &p->l[i];
                if ((l->need & ~from[f].placed) || (from[f].placed >> l->src & 1) || (l->autos && from[f].rows < 3)) continue;
                Path x = from[f];
                x.loop[L] = (unsigned char)i;
                x.placed |= 1u << l->src;
                x.unsorted = lsum(lsum(l->setup, l->run + x.rows), x.unsorted);
                x.rows += l->out;
                if (x.sorted < 0) x.sorted = sorted_by(p, x.loop, L + 1, false, &x.turned);
                x.cost = x.unsorted;
                if (x.sorted >= 0 && x.sorted < nwant) x.cost = lsum(x.unsorted, sort_cost(&p->want, rows, x.sorted)) + 3;
                else x.unsorted -= 2;
                int at = 0;
                while (at < nto && (to[at].placed != x.placed || (to[at].sorted < 0) != (x.sorted < 0))) at++;
                if (at < nto) {
                    const Path *y = &to[at];
                    if (y->cost != x.cost ? y->cost < x.cost : y->rows != x.rows ? y->rows < x.rows : y->unsorted <= x.unsorted) continue;
                } else if (nto < keep) {
                    nto++;
                } else {
                    if (x.cost > to[worst].cost || (x.cost == to[worst].cost && x.unsorted >= to[worst].unsorted)) continue;
                    at = worst;
                }
                to[at] = x;
                worst = 0;
                for (int j = 1; j < nto; j++) {
                    if (to[j].cost > to[worst].cost || (to[j].cost == to[worst].cost && to[j].unsorted > to[worst].unsorted)) worst = j;
                }
            }
        }
        if (!nto) return false;
        memcpy(from, to, sizeof(Path) * (size_t)nto);
        nfrom = nto;
    }
    *best = from[0];
    for (int f = 1; f < nfrom; f++) {
        if (from[f].cost < best->cost) *best = from[f];
    }
    return true;
}

/* ---- what the query wants sorted ---- */

static void want(Plan *p, const Expr *e, bool desc, const Select *q) {
    Wanted *w = &p->want;
    if (e->kind == EX_LITERAL && e->lit.type == VT_INT && !e->bound && !e->truefalse && e->lit.u.i > 0 && e->lit.u.i <= q->ncols) {
        for (int i = 0; i < q->ncols; i++) {
            if (q->cols[i].e->kind == EX_STAR) return; /* (its number is another then) */
        }
        e = q->cols[e->lit.u.i - 1].e;
    }
    if (e->konst || w->n == WANTED) return;
    w->desc[w->n] = desc;
    w->reads[w->n] = reads(p->sc->sl, e);
    w->e[w->n++] = e;
}

static void find_wanted(Plan *p) {
    const Select *q = p->sc->ctx->sel;
    Wanted *w = &p->want;
    w->limit = -1;
    if (!q || q->from != p->sc->items) return;
    if (q->ngroup) {
        w->any = w->group = true;
        for (int i = 0; i < q->ngroup; i++) want(p, q->group[i], false, q);
        return;
    }
    for (int i = 0; i < q->ncols; i++) {
        if (agg_find(q->cols[i].e)) return; /* one row */
    }
    if (q->norder) {
        for (int i = 0; i < q->norder; i++) want(p, q->order[i].e, q->order[i].desc, q);
        if (q->limit && q->limit->kind == EX_LITERAL && q->limit->lit.type == VT_INT && q->limit->lit.u.i >= 0) w->limit = lest((uint64_t)q->limit->lit.u.i);
    } else if (q->distinct) {
        w->any = true;
        for (int i = 0; i < q->ncols; i++) {
            if (q->cols[i].e->kind != EX_STAR) want(p, q->cols[i].e, false, q);
        }
    }
}

/* ---- LEFT JOINs that are none ---- */

/* Is e NULL whenever source k's columns are? */
static bool null_with(const SourceList *sl, int k, const Expr *e) {
    if (!e) return false;
    switch (e->kind) {
    case EX_COLUMN: return access_level_col(sl, k, e) >= 0;
    case EX_CAST: case EX_COLLATE: return null_with(sl, k, e->a);
    case EX_UNARY: return null_with(sl, k, e->a);
    case EX_BINARY:
        if (e->op == OP_IS || e->op == OP_ISNOT || e->op == OP_AND || e->op == OP_OR || e->op == OP_PTR || e->op == OP_PTR2) return false;
        return null_with(sl, k, e->a) || null_with(sl, k, e->b);
    default: return false;
    }
}

/* Does the condition fail for a row of NULLs of source k? */
static bool rejects_nulls(const SourceList *sl, int k, const Expr *w) {
    if (!w) return false;
    if (w->kind == EX_BINARY && w->op == OP_AND) return rejects_nulls(sl, k, w->a) || rejects_nulls(sl, k, w->b);
    if (w->kind == EX_BINARY && w->op == OP_OR) return rejects_nulls(sl, k, w->a) && rejects_nulls(sl, k, w->b);
    if (w->kind == EX_BINARY && w->op == OP_ISNOT && w->b->kind == EX_LITERAL && w->b->lit.type == VT_NULL) return null_with(sl, k, w->a);
    if (w->kind == EX_BETWEEN && !w->rown) return null_with(sl, k, w->a);
    if (w->kind == EX_IN && !w->rown) return w->nargs > 0 && !w->sub && null_with(sl, k, w->a); /* (NOT IN of nothing is true) */
    return null_with(sl, k, w);
}

/* A LEFT JOIN whose rows of NULLs WHERE or the ON of an inner join drops
 * is an inner join: its table may be looped over first, too. */
static void drop_fills(Scan *sc, const Expr *where) {
    const int n = sc->sl->n;
    for (int k = 1; k < n; k++) {
        if (!sc->fills[k]) continue;
        bool drops = rejects_nulls(sc->sl, k, where);
        for (int j = 1; j < n && !drops; j++) drops = !sc->fills[j] && rejects_nulls(sc->sl, k, sc->items[j].on);
        if (drops) sc->fills[k] = false;
    }
}

/* ---- the results ---- */

bool access_reorders(const Scan *sc) {
    for (int k = 0; k < sc->sl->n; k++) {
        if (sc->sl->src[k].lateral) return false; /* it reads the items before it */
    }
    return !sc->rj;
}

const Expr *access_cond(const Scan *sc, const Expr *where, int k, int j) {
    if (j == 0) return sc->fills[k] || sc->rj ? NULL : where;
    if (j == k) return sc->items[k].on;
    return sc->fills[k] || sc->fills[j] || sc->rj ? NULL : sc->items[j].on;
}

/* Which columns of level k's table SQLite's automatic index would look up:
 * those of all equalities with what is placed before it. */
static bool *auto_columns(Scan *sc, const Plan *p, int k, uint32_t placed) {
    const Table *t = sc->sl->src[k].t;
    bool *cols = arena_alloc(sc->ctx->arena, (size_t)t->ncols + 1);
    bool any = false;
    for (int i = 0; i < p->nt; i++) {
        for (int x = 0; x < 2; x++) {
            const Handle *h = &p->t[i].h[x];
            if (h->autos && h->src == k && !(h->need & ~placed)) any = cols[h->col] = true;
        }
    }
    return any ? cols : NULL;
}

/* What the subqueries read counts, too: the columns an index has to hold,
 * the tables a condition needs. */
static bool bind_subqueries(Scan *sc) {
    if (!bind_unrun(sc->ctx)) sc->failed = true;
    return !sc->failed;
}

/* Each inner join's ON is tested as soon as its tables have a row. That may
 * be after its own table's level: the loops have another order, or it
 * names a table further to the right. */
static void place_ons(Scan *sc) {
    const int n = sc->sl->n;
    if (sc->rj || n > 32) return;
    int *at = arena_alloc(sc->ctx->arena, sizeof(int) * (size_t)n);
    bool late = false;
    for (int j = 1; j < n; j++) {
        if (sc->fills[j]) continue;
        const uint32_t r = reads(sc->sl, sc->items[j].on);
        for (int k = 0; k < n; k++) {
            const int level = sc->lvl ? sc->lvl[k] : k;
            if ((r >> k & 1) && level > at[j]) at[j] = level;
        }
        late = late || at[j] > j;
    }
    sc->on_lvl = at;
    if (sc->ord || !late) return;
    sc->ord = arena_alloc(sc->ctx->arena, sizeof(int) * (size_t)n);
    for (int k = 0; k < n; k++) sc->ord[k] = k;
    sc->lvl = sc->ord;
}

static void plan_init(Plan *p, const Scan *sc, const Expr *where) {
    p->sc = sc;
    p->n = sc->sl->n;
    p->nt = p->nl = p->want.n = 0;
    p->want.any = p->want.group = p->raw = false;
    const Select *q = sc->ctx->sel;
    p->own = q && !q->ngroup && q->nres > 0 && q->from == sc->items;
    for (int i = 0; p->own && i < q->nres; i++) p->own = !order_shows(q->res[i]);
    for (int k = 0; k < p->n; k++) {
        const Table *t = sc->sl->src[k].t;
        p->rows[k] = t->auto_index && t->expected ? t->expected - ZERO : N_ROWS;
    }
    add_terms(p, where, 0, false);
    for (int j = 1; j < p->n; j++) add_terms(p, sc->items[j].on, sc->fills[j] ? j : 0, false);
    add_terms(p, sc->derived, 0, true);
    find_wanted(p);
    for (int k = 0; k < p->n; k++) source_loops(p, k);
    for (int i = 0; sc->first && i < p->nl; i++) { /* (that one before all others) */
        if (p->l[i].src != sc->first - 1) p->l[i].need |= 1u << (sc->first - 1);
    }
}

/* The best order for the rows alone, then with the cost of sorting them. */
static bool plan_best(Plan *p, Path *best) {
    const Select *q = p->sc->ctx->sel;
    const int again = q && q->correlated ? 48 : 0;
    if (!search(p, -1, again, best)) return false;
    if (!p->want.n) return true;
    const int rows = best->rows < 0 ? 1 : best->rows + 1;
    for (int L = 0; L < p->n && p->l[best->loop[L]].finds; L++) { /* a table found by = is not to be walked for its order */
        for (int i = 0; i < p->nl; i++) {
            Loop *l = &p->l[i];
            if (l->src == p->l[best->loop[L]].src && !l->finds && !l->ranges && !l->autos) l->need = UINT32_MAX;
        }
    }
    return search(p, rows, again, best);
}

static void plan_order(Scan *sc, const Expr *where) {
    const SourceList *sl = sc->sl;
    const int n = sl->n;
    sc->lvl = sc->ord = NULL;
    sc->autos = NULL;
    sc->walk = NULL;
    if (access_reorders(sc)) drop_fills(sc, where);
    access_terms(sc, where);
    if (access_reorders(sc)) access_derive(sc);
    if (n < 2 || !bind_subqueries(sc) || n > PLANNED || sc->rj) return;
    Arena *a = sc->ctx->arena;
    Plan plan, *p = &plan; /* (not in the arena: a subquery is planned in each run) */
    plan_init(p, sc, where);
    if (!access_reorders(sc)) {
        for (int i = 0; i < p->nl; i++) p->l[i].need |= (1u << p->l[i].src) - 1;
    }
    Path best;
    if (!plan_best(p, &best)) return;
    sc->autos = arena_alloc(a, sizeof *sc->autos * (size_t)n);
    const Loop *first = &p->l[best.loop[0]];
    if (first->order == BY_INDEX && !first->finds && !first->ranges) {
        sc->walk = first->key;
        sc->walk_back = best.turned;
    }
    uint32_t placed = 0;
    bool moved = false;
    int *ord = arena_alloc(a, sizeof(int) * (size_t)n), *lvl = arena_alloc(a, sizeof(int) * (size_t)n);
    for (int L = 0; L < n; L++) {
        const Loop *l = &p->l[best.loop[L]];
        ord[L] = l->src;
        lvl[l->src] = L;
        moved = moved || l->src != L;
        if (l->autos) sc->autos[l->src] = auto_columns(sc, p, l->src, placed);
        placed |= 1u << l->src;
    }
    if (!moved) return;
    sc->ord = ord;
    sc->lvl = lvl;
}

/* A subquery that runs again for each outer row keeps the first run's plan:
 * nothing it depends on changes within a statement. */
struct JoinPlan {
    const Expr *where;
    Scan as; /* its plan's fields only */
    RowOrder one; /* one table: how its rows come */
};

RowOrder access_row_order(Scan *sc, const Expr *where) {
    static bool none[1];
    RowOrder o = {ROWS_AS_THEY_ARE, NULL, false, false, false};
    const Table *t = sc->sl->src[0].t;
    if (!t->indexes.len && !t->keys.len) return o;
    Select *q = sc->ctx->sel;
    if (q && q->plan && q->plan->where == where && q->from == sc->items) return q->plan->one;
    if (!bind_subqueries(sc)) return o;
    sc->fills = none;
    Plan p;
    Path best;
    plan_init(&p, sc, where);
    if (plan_best(&p, &best)) {
        const Loop *l = &p.l[best.loop[0]];
        o.how = l->order == BY_INDEX ? ROWS_BY_INDEX : l->order == BY_ROWID ? ROWS_BY_ROWID : ROWS_AS_THEY_ARE;
        o.key = l->key;
        o.back = best.turned;
        /* rows to be sorted that would come sorted for each value of an IN
         * list are read as if they were not to be */
        bool back = false;
        if (best.sorted <= 0 && p.want.n && !p.want.any && l->order == BY_INDEX && sorted_by(&p, best.loop, 1, true, &back) == p.want.n) o.back = back;
        o.finds = l->finds || l->ranges;
        o.covers = l->order == BY_INDEX && !o.finds && covered(&sc->sl->src[0], l->key);
    }
    if (q && q->correlated && q->from == sc->items) {
        q->plan = arena_alloc(sc->ctx->arena, sizeof *q->plan);
        q->plan->where = where;
        q->plan->one = o;
    }
    return o;
}

/* GROUP BY gives a hundred rows, aggregates alone one, DISTINCT an eighth
 * of what WHERE lets through; without DISTINCT conditions on one table
 * that find no rows are not counted. */
short access_expected(EvalCtx *ctx, const SourceList *sl, const Select *s, bool grouped) {
    int rows = 0;
    if (s->ngroup) {
        rows = lest(100);
    } else if (!grouped && sl->n) {
        rows = N_ROWS;
        Scan sc;
        scan_init(&sc, sl, s->from, ctx);
        if (sl->n > PLANNED || sc.rj || !access_reorders(&sc)) return 0;
        static bool none[1];
        if (sl->n == 1) sc.fills = none;
        else access_terms(&sc, s->where);
        if (sl->n > 1) access_derive(&sc);
        Plan p;
        Path best;
        plan_init(&p, &sc, s->where);
        if (sl->n == 1 && !s->distinct) {
            p.nl = 0;
            p.raw = true;
            source_loops(&p, 0);
        }
        if (!plan_best(&p, &best)) return 0;
        rows = best.rows < MOST ? best.rows : MOST;
    }
    if (s->distinct && !(sl->n && rows <= 1)) rows -= 30;
    return expected_limit((short)(ZERO + rows), s->limit);
}

static void take_plan(Scan *sc, const Scan *from) {
    sc->ord = from->ord;
    sc->lvl = from->lvl;
    sc->on_lvl = from->on_lvl;
    sc->fills = from->fills;
    sc->walk = from->walk;
    sc->walk_back = from->walk_back;
    sc->autos = from->autos;
    sc->terms = from->terms;
    sc->derived = from->derived;
}

void access_plan_order(Scan *sc, const Expr *where) {
    Select *q = sc->ctx->sel;
    if (q && q->from != sc->items) q = NULL;
    if (sc->first) q = NULL;
    if (q && q->plan && q->plan->where == where) {
        take_plan(sc, &q->plan->as);
        return;
    }
    plan_order(sc, where);
    if (!sc->failed) place_ons(sc);
    if (!q || !q->correlated || sc->failed) return;
    q->plan = arena_alloc(sc->ctx->arena, sizeof *q->plan);
    q->plan->where = where;
    take_plan(&q->plan->as, sc);
}
