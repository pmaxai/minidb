/* The ways to go through one table: its rowids, each of its indexes by the
 * conditions they fit or from end to end, an automatic index; with what
 * SQLite's planner thinks they cost without statistics (joincost.c). */
#include "hashjoin.h"
#include "joincost_int.h"
#include "labels.h"
#include "vecscan.h"
#include "xvals.h"

#include <string.h>

static int most(int a, int b) { return a > b ? a : b; }

/* Whether b need not be looked at where a is there. */
static bool beats(const Loop *a, const Loop *b) {
    if ((a->need & ~b->need) || a->sort != b->sort) return false;
    if (b->autos && a->finds) return true;
    if (b->not_null && !a->key) return false; /* (SQLite has it beside a scan: `rate` counts it) */
    return a->setup <= b->setup && a->run <= b->run && a->out <= b->out;
}

/* How many conditions l finds rows by (BETWEEN is two); *whole: these. */
static int nterms(const Plan *p, const Loop *l, uint64_t *whole) {
    int n = 0;
    *whole = 0;
    for (int i = 0; i < p->nt; i++) {
        const bool two = p->t[i].w->kind == EX_BETWEEN && !(l->halves >> i & 1);
        if (!(l->terms >> i & 1)) continue;
        n += 1 + two;
        *whole |= (uint64_t)two << i;
    }
    return n;
}

/* Does index loop b use all that a finds rows by, and more? (Not if a holds
 * all that is read and b does not; by an expression does not count, nor for
 * SQLite.) */
static bool uses_more(const Plan *p, const Loop *a, const Loop *b) {
    uint64_t wa, wb;
    return !(a->terms & ~b->terms) && nterms(p, a, &wa) < nterms(p, b, &wb) && !(wa & ~wb) && !(a->run > b->run && a->out > b->out) && (!a->covers || a->by_item || (b->covers && !b->by_item));
}

/* Then it is taken to be the better one. */
static void rate(const Plan *p, Loop *l, int from) {
    for (int i = from; i < p->nl && l->key; i++) {
        const Loop *o = &p->l[i];
        if (!o->key) continue;
        if (uses_more(p, o, l)) {
            if (o->run < l->run) l->run = o->run;
            if (o->out - 1 < l->out) l->out = o->out - 1;
        } else if (uses_more(p, l, o)) {
            const int run = o->not_null && o->sort == l->sort && o->run > N_ROWS + 17 ? N_ROWS + 17 : o->run; /* (then it seems to cost just more than a scan) */
            if (run > l->run) l->run = run;
            if (o->out + 1 > l->out && run == o->run) l->out = o->out + 1;
        }
    }
}

/* Rows out: each condition on what is there by then drops some, an equality
 * leaves a quarter of the table at most. */
static void add_loop(Plan *p, Loop l) {
    const uint32_t there = l.need | 1u << l.src;
    uint64_t used = l.terms;
    int drop = 0;
    for (int i = 0; i < p->nt; i++) {
        if ((l.terms >> i & 1) && p->t[i].of) used |= 1ull << (p->t[i].of - 1);
    }
    for (int i = 0; i < p->nt && !l.autos && !p->raw; i++) {
        const Term *t = &p->t[i];
        if (t->derived || !(t->reads >> l.src & 1) || (t->reads & ~there) || (used >> i & 1)) continue;
        l.out += t->said ? t->odds : -t->lowers;
        if (t->eq && !t->said && drop < (t->small ? 10 : 20)) drop = t->small ? 10 : 20;
    }
    drop += l.less;
    if (l.out > p->rows[l.src] - drop && !l.autos) l.out = p->rows[l.src] - drop;
    if (!p->side) {
        jc_add_loop(p, l);
    } else if (l.terms && !l.autos) {
        jc_cost_add(p->side, l.need, l.run, l.out);
    }
}

void jc_add_loop(Plan *p, Loop l) {
    int kept = p->nl;
    while (kept > 0 && p->l[kept - 1].src == l.src) kept--;
    rate(p, &l, kept);
    int at = kept; /* (it takes the place of the first it beats: of those that cost the same the first is used) */
    for (; at < p->nl; at++) {
        if (beats(&p->l[at], &l)) return;
        if (beats(&l, &p->l[at])) break;
    }
    if (at == LOOPS) return;
    if (at == p->nl) p->nl++;
    p->l[at] = l;
    kept = at + 1;
    for (int i = kept; i < p->nl; i++) {
        if (!beats(&l, &p->l[i])) p->l[kept++] = p->l[i];
    }
    p->nl = kept;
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

/* What one side of a range leaves of the rows. */
typedef struct Side {
    const Term *t;
    bool null; /* IS NOT NULL: all */
} Side;

static int side_less(Side s) { return s.t->said ? s.t->odds : s.null ? 0 : -20; }

static int bounded(int rows, Side a, const Side *b) { /* a quarter for each side, another for both */
    const int less = rows + side_less(a) + (b ? side_less(*b) + (!a.t->said && !b->t->said ? -20 : 0) : 0), least = rows - (b ? 2 : 1);
    const int r = less < 10 ? 10 : less;
    return r < least ? r : least;
}

/* Does a search by index l.key find all that is read in it? Not for rows of a
 * WITHOUT ROWID table that are to be updated: SQLite counts a way to the row
 * then, if it searches the index (if it walks all of it, it does not). */
static bool search_covers(const Plan *p, const Loop *l) {
    return l->covers && (!p->sc->changes || l->key->primary || !p->sc->sl->src[l->src].t->norowid);
}

/* The loops over index l.key (or the rowids: NULL) from its column number
 * l.neq on (after the last: the rowid), l's columns before it fixed. at: L-cost of an entry, many: of
 * the IN lists so far. */
static void index_loops(Plan *p, Loop l, bool covers, int at, int many) {
    const TableKey *k = l.key;
    if (k) l.covers = covers;
    const Table *t = p->sc->sl->src[l.src].t;
    const int nkey = k ? k->n : 1, c = k && l.neq < nkey && k->cols[l.neq] != t->ipk ? k->cols[l.neq] : t->ncols;
    static const unsigned char fan[5] = {33, 32, 30, 28, 27}; /* rows of one key: 10, 9, 8, 7, 6 */
    const int found = l.out;
    for (int i = 0; i < p->nt; i++) {
        const Handle *h = l.terms >> i & 1 ? NULL : jc_handle(&p->t[i], l.src, c);
        const bool last = k && l.neq == nkey;
        if (!h || (k && !last && h->coll != key_coll(t, k, l.neq) && !(h->null && h->how == H_EQ))) continue;
        const bool range = h->how < H_EQ;
        if (last && !range) continue; /* (the rowid itself finds the row) */
        int in = h->how == H_IN ? h->many : 0;
        for (int j = 0; j < p->nt && in && p->t[i].w->rown; j++) { /* (a, b) IN (…): one list */
            if ((l.terms >> j & 1) && p->t[j].w == p->t[i].w) in = 0;
        }
        Loop m = l;
        m.need |= h->need;
        m.terms |= 1ull << i;
        if (range) {
            m.ranges = true;
            if (h->how != H_BETWEEN && p->t[i].w->kind == EX_BETWEEN) m.halves |= 1ull << i;
            int both = h->how;
            Side own = {&p->t[i], h->null}, other = own; /* (BETWEEN: both are its) */
            for (int j = i + 1; j < p->nt && both != H_BETWEEN; j++) { /* the other side */
                const Handle *o = jc_handle(&p->t[j], l.src, c);
                if (!o || o->how >= H_EQ || (o->how | both) != H_BETWEEN || (k && !last && o->coll != h->coll)) continue;
                m.need |= o->need;
                m.terms |= 1ull << j;
                if (o->how == H_BETWEEN) m.halves |= 1ull << j;
                other = (Side){&p->t[j], o->null};
                both = H_BETWEEN;
            }
            m.out = bounded(found, own, both == H_BETWEEN ? &other : NULL);
            m.not_null = h->null && both != H_BETWEEN;
        } else {
            m.finds = true;
            m.neq++;
            const bool whole = m.neq == nkey && (!k || l.unique);
            const int usual = whole ? 0 : m.neq <= 5 ? fan[m.neq - 1] : 23;
            if (p->t[i].said && k && c < t->ncols) m.odd = found + p->t[i].odds - in - usual;
            else m.odd += h->null ? 10 : 0;
            m.out = usual + m.odd;
            m.nulls |= h->null || h->is;
            if (whole && !in && !many && !m.nulls) m.order = BY_ONE_ROW;
        }
        const int rows = m.out;
        m.run = jc_sum(l.less ? jc_log(N_ROWS - l.less) : N_LOG, rows + (k ? 1 + at : 16)); /* (the table's own rows are wider than its search needs) */
        if (k && !covers) m.run = jc_sum(m.run, rows + 16);
        m.run += in + many;
        m.out += in + many;
        add_loop(p, m);
        if (k && !range && m.neq < k->n + !t->norowid) {
            m.out = rows;
            m.order = BY_INDEX;
            index_loops(p, m, covers, at, many + in);
        }
    }
}

/* (Every index of a WITHOUT ROWID table holds its key, that one all columns.
 * SQLite does not see so of UNIQUE in the table's own definition.) */
bool jc_covered(const Source *s, const TableKey *k) {
    const Table *t = s->t;
    if (t->norowid && k->primary) return true;
    bool all = false; /* (for SQLite a generated column reads all others) */
    for (int c = 0; c < t->ncols; c++) all |= s->used && s->used[c] && t->cols[c].gen_sql;
    for (int c = 0; c < t->ncols; c++) {
        if (all && t->cols[c].gen_sql && !t->cols[c].gen_stored) return false;
        bool in = !s->used || (!s->used[c] && !all) || c == t->ipk || (k->name && labels_hold(t, c));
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
        if (c == sl->src[s].t->ipk || c == sl->src[s].t->ncols || labels_hold(sl->src[s].t, c) || (sl->src[s].t->norowid && k->primary)) return true;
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

/* Is w = (or <, ...) between two columns (one may be of a query around this
 * one)? For SQLite that is two conditions, one for each. BETWEEN is three. */
static int copies(const Plan *p, const Expr *w) {
    if (w->kind == EX_BETWEEN && !w->negated && !w->rown) return 2 + (w->b->kind == EX_COLUMN && !jc_is_fixed(p, w->b)) + (w->c->kind == EX_COLUMN && !jc_is_fixed(p, w->c));
    if (jc_is_null(w) && w->op == OP_ISNOT) return w->a->kind == EX_COLUMN && !w->a->depth; /* (… also x > NULL) */
    if (w->kind != EX_BINARY || !(w->op == OP_EQ || (w->op >= OP_LT && w->op <= OP_GE))) return 0;
    return w->a->kind == EX_COLUMN && w->b->kind == EX_COLUMN && !jc_is_fixed(p, w->b);
}

/* L of reading the table's rows while index k is walked: the first
 * conditions that need nothing else of the row (also those on other tables)
 * spare some, equalities the most. */
static int walk_rows(const Plan *p, int s, const TableKey *k) {
    int n = N_ROWS + 16, more = 0;
    for (int i = 0; i < p->nt && !p->t[i].derived; i++) {
        const Expr *w = p->t[i].w;
        if (!in_index(p->sc->sl, s, k, w)) return n;
        const int by = p->t[i].eq && !(jc_reads(p, w->a) & jc_reads(p, w->b)) ? 20 : 1;
        n -= by;
        more += copies(p, w) * by;
    }
    return n - more;
}

/* The column of source s that the wanted term i is, in whatever collation. */
int jc_wanted_column(const Plan *p, int s, int i) {
    const Expr *e = p->want.e[i];
    while (e->kind == EX_COLLATE) e = e->a;
    return jc_column(p->sc, s, e);
}

/* May walking the index (NULL: the rowids) help with what is sorted by?
 * SQLite tries it where any of its columns, or the rowid, is among that. */
static bool gives_order(const Plan *p, int s, const TableKey *k) {
    for (int i = 0; i < p->want.n; i++) {
        const int c = jc_wanted_column(p, s, i);
        if (c == p->sc->sl->src[s].t->ncols) return true;
        for (int j = 0; k && j < k->n && c >= 0; j++) {
            if (c == k->cols[j]) return true;
        }
    }
    return false;
}

/* The table's index number i: the unique ones, then the others. */
#define KEY_AT(t, i) ((i) < (t)->keys.len ? &(t)->keys.items[i] : &(t)->indexes.items[(i) - (t)->keys.len])


int jc_sort_columns(const Table *t, const TableKey *k, SortCol *c) {
    int n = 0;
    for (int j = 0; k && j < k->n && n < SORT_COLS - 1; j++) c[n++] = (SortCol){k->cols[j] == t->ipk ? t->ncols : k->cols[j], key_coll(t, k, j), k->desc && k->desc[j]};
    if (!t->norowid || !k) {
        c[n++] = (SortCol){t->ncols, 0, false};
        return n;
    }
    const int own = n;
    const TableKey *pk = labels_key(t);
    for (int j = 0; j < pk->n && n < SORT_COLS && !k->primary; j++) {
        bool there = false;
        for (int i = 0; i < own; i++) there |= c[i].col == pk->cols[j] && c[i].coll == key_coll(t, pk, j);
        if (!there) c[n++] = (SortCol){pk->cols[j], key_coll(t, pk, j), !labels_forward(t, k) && pk->desc && pk->desc[j]};
    }
    for (int i = 0; i < t->ncols && n < SORT_COLS && k->primary; i++) { /* (the table itself) */
        if (!labels_hold(t, i) && !(t->cols[i].gen_sql && !t->cols[i].gen_stored)) c[n++] = (SortCol){i, 0, false};
    }
    return n;
}

/* How wide an entry of index k is. */
static int index_width(const Table *t, const TableKey *k) {
    int w = 0;
    if (t->norowid && k->primary) { /* (the table itself) */
        for (int c = 0; c < t->ncols; c++) w += t->cols[c].gen_sql && !t->cols[c].gen_stored ? 0 : width(&t->cols[c]);
        return w;
    }
    SortCol c[SORT_COLS];
    const int n = jc_sort_columns(t, k, c);
    for (int j = 0; j < n; j++) w += c[j].col >= 0 && c[j].col < t->ncols ? width(&t->cols[c[j].col]) : 1;
    return w;
}

/* Loops over the partial indexes of a table (thought to have half of its rows) and those on expressions, the newest
 * first: those with numbers from `from` up to `to`. */
static bool partial_loops(Plan *p, Loop l, const Expr *where, int wide, uint64_t from, uint64_t to) {
    enum { HALF = N_ROWS - 10 };
    const Source *src = &p->sc->sl->src[l.src];
    const char *by = src->indexed_by; /* (then it is that one) */
    bool any = false;
    int n = 0;
    const XPath *x = src->t->xindexes.len ? xpaths_of(p->sc->ctx->db, src->t, &n) : NULL;
    for (int i = n - 1; i >= 0; i--) {
        if (!x[i].x || x[i].seq < from || x[i].seq >= to || (x[i].where && (!where || !ix_holds(p->sc->ctx->arena, where, src->t, x[i].where)))) continue;
        const TableKey *k = x[i].plain.n ? &x[i].plain : jc_item_key(p, l.src, x, n, i);
        if (!k || (by && (!k->name || ascii_casecmp_n(by, strlen(by), k->name, strlen(k->name)) != 0))) continue;
        any = true;
        const int rows = x[i].where ? HALF : N_ROWS;
        l.key = k;
        l.unique = x[i].unique;
        l.width = jc_l((uint64_t)index_width(src->t, k) * 4);
        const Select *q = p->sc->ctx->sel; /* (none, or another: SQLite looks at the columns of the table alone) */
        l.covers = jc_item_covers(p, l.src, &x[i], &l.by_item) || ((!k->path || !q || q->from != p->sc->items) && jc_covered(src, k));
        l.sort = gives_order(p, l.src, k) ? (int)(src->t->keys.len + src->t->indexes.len) + i + 2 : 0;
        const int at = 15 * l.width / (wide ? wide : 1), walk = rows + 1 + at;
        l.out = rows;
        l.less = N_ROWS - rows;
        l.run = l.covers ? walk : jc_sum(walk, walk_rows(p, l.src, k) - l.less);
        const bool barred = k->path && p->sc->rj && l.src == p->n - 1; /* (SQLite walks none on expressions for the table of a RIGHT JOIN) */
        if (!barred && (x[i].where || src->t->norowid || (l.covers && l.width < wide && !p->sc->changes) || l.sort || by)) add_loop(p, l);
        index_loops(p, l, search_covers(p, &l), at, 0);
    }
    return any;
}

void jc_source_loops(Plan *p, int s) {
    const Scan *sc = p->sc;
    const Source *src = &sc->sl->src[s];
    const Table *t = src->t;
    const FromItem *it = &sc->items[s];
    uint32_t before = 0;
    bool stay = false;
    for (int i = 0; i <= s; i++) { /* (a CROSS JOIN b JOIN c: c after a, too, in 3.55) */
        const FromItem *x = &sc->items[i];
        const bool cross = x->join == JOIN_CROSS && !x->comma && i && (!sc->first || sc->led); /* (else the nearest rows of one table are to come first: jointopk.c) */
        before = sc->fills[i] || cross ? before | ((1u << i) - 1) : stay ? before : 0;
        stay = stay || cross;
    }
    for (int i = 0; i < sc->sl->n; i++) before |= i != s && sc->items[i].leads ? 1u << i : 0;
    const bool stored = t->auto_index && !t->folds;
    const int rows = p->rows[s], halves = jc_log(rows);
    int wide = t->ipk < 0;
    for (int c = 0; c < t->ncols; c++) wide += width(&t->cols[c]);
    wide = jc_l((uint64_t)wide * 4);
    if (t->fts) { /* (fts5's own estimates: 25 rows whatever is asked, and no other way than by its MATCH) */
        uint64_t match = 0;
        for (int i = 0; i < p->nt; i++) {
            const Term *x = &p->t[i];
            if (x->w->kind != EX_MATCH || !jc_for_source(p, x, s)) continue;
            const uint32_t text = access_reads(sc->sl, x->w->b); /* (the tables it is of) */
            if (text >> s & 1) continue;
            match |= 1ull << i;
            before |= text;
        }
        add_loop(p, (Loop){.src = s, .need = before, .terms = match, .run = match ? 100 : 199, .out = 46, .finds = match != 0, .order = BY_ROWID});
        for (int i = 0; i < p->nt; i++) {
            const Handle *h = jc_handle(&p->t[i], s, t->ncols);
            if (h && h->how == H_EQ) add_loop(p, (Loop){.src = s, .need = before | h->need, .terms = 1ull << i | match, .run = match ? 66 : 33, .out = match ? 46 : 0, .finds = true, .order = match ? BY_ROWID : BY_ONE_ROW});
        }
        return;
    }
    bool tied = false;
    for (int i = 0; i < p->nt && !it->indexed_by; i++) {
        for (int x = 0; x < 2; x++) {
            const Handle *h = &p->t[i].h[x];
            if (!h->autos || h->src != s || (sc->rj && s == sc->sl->n - 1)) continue; /* (SQLite makes none for a RIGHT JOIN's table) */
            add_loop(p, (Loop){.src = s, .need = before | h->need, .terms = 1ull << i, .setup = most(halves + rows + (stored ? -25 : 28), 0),
                               .run = jc_sum(halves, 43), .out = 43, .autos = true});
            tied = true;
            break;
        }
    }
    for (int i = 0; i < p->nt && !tied; i++) { /* (no lookup in SQLite, but a hash table here, hashjoin.h: before scanning again and again) */
        const Term *x = &p->t[i];
        for (int side = 0; side < 2 && access_is_equal(x->w) && !x->derived && jc_for_source(p, x, s); side++) {
            const Expr *own = side ? x->w->b : x->w->a, *key = side ? x->w->a : x->w->b;
            const uint32_t need = jc_reads(p, key);
            if (jc_reads(p, own) != 1u << s || !need || (need >> s & 1) || !join_hash_usable(own, key)) continue;
            add_loop(p, (Loop){.src = s, .need = before | need, .terms = 1ull << i, .setup = 2 * N_ROWS + 5, .run = jc_sum(halves, 43), .out = 43, .autos = true, .ours = true});
        }
    }
    for (int i = 0; i < p->nt; i++) { /* (rows near a vector of other tables, vecnear.c: the larger table after the other) */
        const uint32_t need = jc_for_source(p, &p->t[i], s) ? near_level_needs(sc, s, p->t[i].w) : 0;
        if (need && need <= (1u << sc->sl->n) - 1) add_loop(p, (Loop){.src = s, .need = before | need, .terms = 1ull << i, .run = rows - 40, .out = rows - 20, .order = BY_ROWID});
    }
    const char *by = src->indexed_by;
    if (!t->norowid && !(by && *by)) {
        const int sort = gives_order(p, s, NULL);
        add_loop(p, (Loop){.src = s, .need = before, .run = rows + 16, .out = rows, .order = BY_ROWID, .sort = sort});
        index_loops(p, (Loop){.src = s, .need = before, .out = N_ROWS, .order = BY_ROWID, .sort = sort}, true, 0, 0);
    }
    if (t->auto_index) return;
    const size_t nk = t->keys.len, all = nk + t->indexes.len;
    uint64_t last = UINT64_MAX;
    bool found = !by || !*by;
    const bool partial = (!by || *by) && t->xindexes.len && !(p->side && p->n > 1);
    const Expr *own = partial ? jc_own_where(p, s) : NULL;
    const Loop part = {.src = s, .need = before, .order = BY_INDEX};
    for (size_t left = all, at_last = all; left--;) { /* (SQLite looks at the newest first: ties) */
        size_t hit = all;
        for (size_t i = 0; i < all; i++) {
            const uint64_t q = KEY_AT(t, i)->seq;
            if ((q < last || (q == last && i < at_last)) && (hit == all || q >= KEY_AT(t, hit)->seq)) hit = i;
        }
        const TableKey *k = KEY_AT(t, hit);
        const bool unique = hit < nk;
        if (partial) found |= partial_loops(p, part, own, wide, k->seq, last);
        last = k->seq;
        at_last = hit;
        if (by && (*by ? !k->name || ascii_casecmp_n(by, strlen(by), k->name, strlen(k->name)) != 0 : !k->primary)) continue;
        found = true;
        const int kw = jc_l((uint64_t)index_width(t, k) * 4);
        const bool covers = jc_covered(src, k);
        const int at = 15 * kw / (wide ? wide : 1);
        Loop l = {.src = s, .need = before, .out = N_ROWS, .order = BY_INDEX, .key = k, .unique = unique, .sort = gives_order(p, s, k) ? (int)hit + 2 : 0, .width = kw, .covers = covers};
        if ((covers && kw < wide && !sc->changes) || t->norowid || l.sort || (by && *by)) {
            const int walk = N_ROWS + 1 + at;
            l.run = covers ? walk : jc_sum(walk, walk_rows(p, s, k));
            add_loop(p, l);
        }
        index_loops(p, l, search_covers(p, &l), at, 0);
    }
    if (partial) found |= partial_loops(p, part, own, wide, 0, last);
    jc_side_loops(p, s);
    if (!found) add_loop(p, (Loop){.src = s, .need = before, .run = rows + 16, .out = rows, .order = BY_ROWID}); /* (another table's index: an error in SQLite) */
}
