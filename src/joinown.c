/* The order of a join's loops by the tables' real sizes, for queries whose
 * result does not show the order of the rows: counts, sums, minima and
 * maxima of all rows or of groups; and for the rows themselves when the
 * caller sorts them (Scan.sorts). Everywhere else the loops follow
 * SQLite's planner (joincost.c), which without statistics takes every table
 * for a million rows: SELECT count(*) FROM o JOIN c ON c.id = o.cust WHERE
 * c.name LIKE '%99%' reads all orders there, here those of the few
 * customers that pass.
 *
 * Costs are nanoseconds. How many rows pass a table's own conditions is
 * tried on a sample; how many rows a key has is read off a built index, or
 * estimated from equal values in a sample. */
#include "functions.h"
#include "aggregate.h"
#include "colcache.h"
#include "colindex.h"
#include "exec_int.h"
#include "hashjoin.h"
#include "inset.h"
#include "narrow_int.h"
#include "vecscan.h"

#include <math.h>
#include <string.h>

#ifndef OWN_ROWS
#define OWN_ROWS 4096
#endif

enum { TABLES = 6, LINKS = 32, EARLY = 8, WAYS = 24, SAMPLE = 128, PAIRS = 128, SMALL_TABLE = 8192, LARGE_SAMPLE = 1024, SIZE_CACHED = 16384, FEW = 2000, COPIED = 2048 /* scan_cc.c */, AGAIN = 256 /* ixpick.c automatic */, SETS_NS = 50000 /* what a set may take */ };

/* ---- does the order show? ---- */

static bool plain_aff(int aff) { return aff == AFF_INTEGER || aff == AFF_REAL || aff == AFF_NUMERIC || aff == AFF_TEXT; }

bool looks_alike(const Expr *e) {
    if (!e || e->konst) return true;
    if (expr_collation(e)) return false;
    if (e->kind == EX_COLUMN) return plain_aff(e->aff);
    if (e->sub || e->win || !looks_alike(e->a) || !looks_alike(e->b) || !looks_alike(e->c)) return false;
    for (int i = 0; i < e->nargs; i++) {
        if (!looks_alike(e->args[i])) return false;
    }
    return true;
}

/* Is column c of t (its number of columns: the rowid) different for each row? */
static bool one_row(const Table *t, int c) {
    if (c < 0) return false;
    if (c == t->ncols || c == t->ipk) return true;
    for (size_t i = 0; i < t->keys.len; i++) {
        if (t->keys.items[i].n == 1 && t->keys.items[i].cols[0] == c && !key_coll(t, &t->keys.items[i], 0)) return true;
    }
    return false;
}

/* Is column e of the current query one value per group? It is a GROUP BY
 * term, or its table has one row per group: by such a term, or by an
 * equality of its key with a column of which this is true (SELECT u.name …
 * JOIN users u ON u.id = c.user_id GROUP BY c.user_id). seen: tables this
 * is being asked for already. */
static bool grouped_by(const Scan *sc, const Select *q, const Expr *e, uint32_t seen) {
    const SourceList *sl = sc->sl;
    const int s = access_src_of_col(sl, e->col);
    if (s < 0) return false;
    const Table *t = sl->src[s].t;
    for (int i = 0; i < q->ngroup; i++) {
        const Expr *g = q->group[i];
        if (g->kind != EX_COLUMN || g->depth) continue;
        const int c = access_level_col(sl, s, g);
        if (g->col == e->col || (one_row(t, c) && (c == t->ncols || c == t->ipk || t->cols[c].not_null))) return true;
    }
    if (!sc->terms || s >= 32 || (seen >> s & 1)) return false;
    const Expr *w;
    int from;
    for (int i = 0; access_term(sc, i, &w, &from); i++) {
        if (w->kind != EX_BINARY || w->op != OP_EQ || w->coll || (sc->fills[from] ? from != s : sc->fills[s])) continue;
        for (int side = 0; side < 2; side++) {
            const Expr *own = side ? w->b : w->a, *key = side ? w->a : w->b;
            if (key->kind == EX_COLUMN && !key->depth && one_row(t, access_level_col(sl, s, own)) && grouped_by(sc, q, key, seen | 1u << s)) return true;
        }
    }
    return false;
}

static bool shows(const Scan *sc, const Select *q, const Expr *e) {
    if (!e || e->konst) return false;
    for (int i = 0; i < q->ngroup; i++) {
        if (e == q->group[i]) return false;
    }
    if (e->kind == EX_COLUMN) return e->depth == 0 && !grouped_by(sc, q, e, 0);
    if (e->win || e->sub) return true;
    if (e->kind == EX_FUNC && aggregate_kind(e) != AGG_NONE) {
        const AggKind k = aggregate_kind(e);
        if (k == AGG_MIN || k == AGG_MAX) return !looks_alike(e->args[0]);
        return k != AGG_COUNT_STAR && k != AGG_COUNT && k != AGG_SUM && k != AGG_AVG && k != AGG_TOTAL;
    }
    if (e->kind == EX_FUNC && e->fdef && e->fdef->nondet) return true;
    if (shows(sc, q, e->a) || shows(sc, q, e->b) || shows(sc, q, e->c)) return true;
    for (int i = 0; i < e->nargs; i++) {
        if (shows(sc, q, e->args[i])) return true;
    }
    return false;
}

bool own_order_free(const Scan *sc) {
    const Select *q = sc->ctx->sel;
    if (!q || q->from != sc->items) return false;
    if (q->any_order && !q->limit && !q->offset) return true; /* (a set to whoever asked) */
    if (!q->nres || q->distinct || q->outer_aggs) return false;
    bool grouped = q->ngroup > 0;
    for (int i = 0; i < q->nres && !grouped; i++) grouped = agg_find(q->res[i]) != NULL;
    if (!grouped) return false;
    for (int i = 0; i < q->ngroup; i++) {
        if (!looks_alike(q->group[i])) return false;
    }
    for (int i = 0; i < q->nres; i++) {
        if (shows(sc, q, q->res[i])) return false;
    }
    for (int i = 0; i < q->norder; i++) {
        if (!(q->order_ref && q->order_ref[i] >= 0) && shows(sc, q, q->order[i].e)) return false;
    }
    return !shows(sc, q, q->having);
}

/* ---- sizes ---- */

/* The i-th of `tries` rows of n: one out of each stretch, by chance. (Evenly
 * spread ones have the values of generated rows again and again, or, as i
 * times a constant, never twice.) */
static size_t sampled(size_t i, size_t tries, size_t n) {
    const size_t at = (size_t)((double)i * (double)n / (double)tries), step = n / tries;
    return step > 1 ? at + (size_t)mix64(i + 1) % step : at;
}

/* … of any row, by chance alone, for the pairs of rows with equal values:
 * rows of one key often lie side by side, and one out of each stretch would
 * hardly ever find two of them. */
static size_t any_row(size_t i, size_t n) { return (size_t)(mix64(i + 1) % n); }

static bool passes(EvalCtx *ctx, const Expr *w, bool *ok) {
    bool yes = false;
    *ok = *ok && eval_test(ctx, w, false, &yes);
    return *ok && yes;
}

/* The share of t's rows that an equality among the conditions own lets
 * through, by the values of its column (1: there is none). */
static double by_value(const Scan *sc, const Table *t, const Expr *own) {
    if (own->kind != EX_BINARY || (own->op != OP_AND && own->op != OP_EQ)) return 1;
    if (own->op == OP_AND) {
        const double a = by_value(sc, t, own->a), b = by_value(sc, t, own->b);
        return a < b ? a : b;
    }
    const Expr *c = own->b->konst || own->b->depth ? own->a : own->b;
    if (c->kind != EX_COLUMN || c->depth) return 1;
    return own_per_key(t, c->col < 0 ? t->ncols : c->col, sc->ctx->arena) / (double)t->rows.len;
}

/* Does e read a rank or another thing that only a search knows of a row? */
static bool of_search(const Expr *e) {
    if (!e || e->konst) return false;
    if (e->kind == EX_FTS_AUX || e->kind == EX_MATCH) return true;
    if (of_search(e->a) || of_search(e->b) || of_search(e->c)) return true;
    for (int i = 0; i < e->nargs; i++) {
        if (of_search(e->args[i])) return true;
    }
    return false;
}

double own_passing(const Scan *sc, const Table *t, const Expr *own) {
    const size_t n = t->rows.len;
    if (!own || !n || of_search(own)) return 1;
    EvalCtx ctx = *sc->ctx;
    DbError scratch = {0};
    ctx.err = &scratch;
    const size_t tries = n < SAMPLE ? n : SAMPLE;
    size_t pass = 0;
    for (size_t i = 0; i < tries; i++) {
        const Row *r = t->rows.items[sampled(i, tries, n)];
        bool ok = true;
        ctx.row = r->vals;
        ctx.rowid = r->rowid;
        pass += passes(&ctx, own, &ok);
        if (!ok) return 1;
    }
    if (pass) return (double)pass / (double)tries;
    const double most = 0.4 / (double)tries, share = by_value(sc, t, own);
    return share < most ? share : most;
}

double own_share(Scan *sc, int s) { return sc->fills[s] ? 1 : own_passing(sc, sc->sl->src[s].t, access_own_terms(sc, s)); }

/* An estimate kept with a column (any thread), made when the table had so many rows. */
typedef struct Kept {
    float rows, is;
} Kept;

/* … as long as it has less than `times` as many, and more than 1/times. */
static bool kept_still(const uint64_t *at, size_t n, double times, double *is) {
    Kept k;
    const uint64_t bits = __atomic_load_n(at, __ATOMIC_RELAXED);
    memcpy(&k, &bits, sizeof k);
    *is = (double)k.is;
    return bits && (double)n < times * (double)k.rows && (double)n * times > (double)k.rows;
}

static void keep_est(uint64_t *at, size_t n, double is) {
    const Kept k = {(float)n, (float)is};
    uint64_t bits;
    memcpy(&bits, &k, sizeof k);
    __atomic_store_n(at, bits, __ATOMIC_RELAXED);
}

/* The share of pairs of rows with equal values in column c, from a sample
 * large enough to tell a thousand rows per key from one, and kept until the
 * table has twice or half as many rows. */
static double equal_pairs(const Table *t, int c) {
    const size_t n = t->rows.len;
    double was;
    if (kept_still(&t->cols[c].alike, n, 2, &was)) return was;
    int64_t *h = xmalloc(sizeof *h * LARGE_SAMPLE);
    size_t m = 0, pairs = 0;
    for (size_t i = 0; i < LARGE_SAMPLE; i++) {
        const Value v = t->rows.items[any_row(i, n)]->vals[c];
        if (v.type != VT_NULL) h[m++] = (int64_t)value_hash(v);
    }
    ints_sort(h, m);
    for (size_t i = 1, run = 1; i <= m; i++, run++) {
        if (i < m && h[i] == h[i - 1]) continue;
        pairs += run * (run - 1) / 2;
        run = 0;
    }
    free(h);
    const double share = (double)pairs * 2 / ((double)LARGE_SAMPLE * (LARGE_SAMPLE - 1));
    keep_est(&t->cols[c].alike, n, share);
    return share;
}

double own_per_key(const Table *t, int c, Arena *a) {
    const size_t n = t->rows.len;
    if (c == t->ncols || c == t->ipk || !n) return 1;
    for (size_t i = 0; i < t->keys.len; i++) {
        if (t->keys.items[i].n == 1 && t->keys.items[i].cols[0] == c) return 1;
    }
    const TableKey *k = colidx_of(t, c);
    if (k && colidx_built(t, k)) { /* (rows of the keys of some rows: many rows' keys come up more often, so by their inverse) */
        double sum = 0, was;
        int tried = 0;
        if (n > LARGE_TABLE_ROWS && kept_still(&t->cols[c].found, n, 1.1, &was)) return was; /* (a join run for each row asks each time) */
        for (int i = 0; i < 16; i++) {
            const uint32_t *pos;
            size_t m = 0;
            const Value v = t->rows.items[n * (size_t)i / 16]->vals[c];
            if (v.type == VT_NULL || !colidx_equal((Table *)t, c, v, a, &pos, &m) || !m) continue;
            sum += 1 / (double)m;
            tried++;
        }
        const double per = tried ? tried / sum : 1;
        if (n > LARGE_TABLE_ROWS) keep_est(&t->cols[c].found, n, per);
        return per;
    }
    /* the fewer values there are, the more pairs of a sample are equal */
    if (n > SMALL_TABLE) {
        const double same = (double)n * equal_pairs(t, c);
        return same > 1 ? same : 1;
    }
    Value v[PAIRS];
    int64_t whole[PAIRS];
    const size_t tries = n < PAIRS ? n : PAIRS;
    size_t pairs = 0, ints = 0;
    for (size_t i = 0; i < tries; i++) {
        v[i] = t->rows.items[n > PAIRS ? any_row(i, n) : i]->vals[c];
        if (v[i].type == VT_INT) { /* (as most keys are) */
            for (size_t j = 0; j < ints; j++) pairs += whole[j] == v[i].u.i;
            whole[ints++] = v[i].u.i;
            continue;
        }
        for (size_t j = 0; j < i && v[i].type != VT_NULL; j++) pairs += v[j].type == v[i].type && value_compare(v[i], v[j]) == 0;
    }
    const double same = (double)n * (double)pairs * 2 / ((double)tries * (double)(tries - 1) + 1);
    return same > 1 ? same : 1;
}

/* ---- costs ---- */

/* What a condition takes for a row, ns. */
static double eval_ns(const Expr *e) {
    if (!e || e->konst || e->kind == EX_COLUMN) return 0;
    double ns = e->kind == EX_LIKE ? 40 : e->kind == EX_BINARY && (e->op == OP_PTR || e->op == OP_PTR2) ? 150 : e->sub ? 40 : 8;
    if (e->kind == EX_FUNC && e->fdef) ns = strncmp(e->fdef->name, "json", 4) == 0 ? 150 : 40;
    ns += eval_ns(e->a) + eval_ns(e->b) + eval_ns(e->c);
    for (int i = 0; i < e->nargs; i++) ns += eval_ns(e->args[i]);
    return ns;
}
#define SUB_NS 250.0
#define SUB_PASS 0.4
enum { SLOW_NS = 40 }; /* (from about here on its answers are kept per row: joinearly.c) */

/* A way to find the rows of source src by an equality with others. */
typedef struct Way {
    int src, col; /* (col -1: of an expression, or several) */
    uint32_t need;
    double matches, look, setup;
} Way;

typedef struct Own {
    const Scan *sc;
    int n, nways;
    bool sets;     /* what follows from x IN (SELECT …) counts (which runs it) */
    double rows[TABLES], pass[TABLES]; /* pass: the share of its rows that its own conditions let through, */
    double test[TABLES];               /* … which take so many ns */
    double first[TABLES], start[TABLES]; /* as the outermost table: so many rows, read in so many ns, */
    double before_any[TABLES];           /* … so many of them before the first row comes, */
    double again[TABLES];                /* … and so many times more rows if not for conditions that follow from other tables' */
    uint32_t before[TABLES];                          /* a LEFT JOIN's table comes after those */
    Way way[WAYS];
    uint32_t links[LINKS]; /* the tables each condition on several of them reads */
    int nlinks;
} Own;

static double miss(double rows) { return rows > SIZE_CACHED ? 45 : 5; }

static void add_way(Own *o, const Expr *mine, const Expr *key, const Expr *w) {
    const Scan *sc = o->sc;
    const uint32_t need = access_reads(sc->sl, key), at = access_reads(sc->sl, mine);
    if (!need || !at || (at & (at - 1)) || (need & at) || o->nways == WAYS) return;
    const int s = __builtin_ctz(at), c = access_level_col(sc->sl, s, mine);
    const Table *t = sc->sl->src[s].t;
    const double n = o->rows[s];
    Way x = {.src = s, .col = c, .need = need, .matches = c >= 0 ? own_per_key(t, c, sc->ctx->arena) : n / 100 + 1};
    /* (of a unique key each row here has one at most: on average so many of
     * them have the key, if some keys come up often others do not at all) */
    const int j = key->kind == EX_COLUMN && !key->depth ? access_src_of_col(sc->sl, key->col) : -1;
    if (j >= 0 && o->rows[j] > 0 && one_row(sc->sl->src[j].t, access_level_col(sc->sl, j, key)) && n / o->rows[j] < x.matches) x.matches = n / o->rows[j];
    const bool rowid = c == t->ncols || (c >= 0 && c == t->ipk);
    if (rowid) {
        x.look = 15 + miss(n);
    } else if (c >= 0 && colidx_covers(t, c) && !w->coll && !access_conv_col(mine->aff, key)) {
        x.look = 60 + 3 * log2(n + 2) + 2 * miss(n);
    } else if (join_hash_usable(mine, key)) {
        x.look = 50 + 2 * miss(n);
        x.setup = 45 * n;
    } else {
        return;
    }
    o->way[o->nways++] = x;
}

/* … by both sides of an OR, all values of a list, or the best of an AND
 * (joinor.c). False: not all find rows. */
static bool way_by(Own *o, int s, const Expr *w, Way *sum) {
    sum->col = -1;
    const bool any = w->kind == EX_BINARY && w->op == OP_OR, all = w->kind == EX_BINARY && w->op == OP_AND;
    if (any || all) {
        Way x = {.src = s}, y = {.src = s};
        const bool a = way_by(o, s, w->a, &x), b = way_by(o, s, w->b, &y);
        if (any ? !(a && b) : !(a || b)) return false;
        *sum = !b || (all && a && x.matches <= y.matches) ? x : y;
        if (any) *sum = (Way){.src = s, .need = x.need | y.need, .matches = x.matches + y.matches, .look = x.look + y.look, .setup = x.setup + y.setup};
        return true;
    }
    const bool in = w->kind == EX_IN && !w->negated && !w->rown && !w->sub;
    if (!in && !(w->kind == EX_BINARY && w->op == OP_EQ && !w->rown)) return false;
    const int was = o->nways;
    for (int i = 0; i < (in ? w->nargs : 1); i++) {
        const Expr *b = in ? w->args[i] : w->b;
        const Way *best = NULL;
        o->nways = was;
        add_way(o, w->a, b, w);
        add_way(o, b, w->a, w);
        for (int j = was; j < o->nways; j++) {
            if (o->way[j].src == s && (!best || o->way[j].matches < best->matches)) best = &o->way[j];
        }
        o->nways = was;
        if (!best) return false;
        *sum = (Way){.src = s, .need = sum->need | best->need, .matches = sum->matches + best->matches, .look = sum->look + best->look, .setup = sum->setup + best->setup};
    }
    return true;
}

/* The cost of the loops in the order at[0 .. n), and how many rows come of
 * them. */
/* The share of all pairs that conditions on s and tables among placed leave, where none finds rows. */
static double cross_share(const Own *o, int s, uint32_t placed) {
    for (int i = 0; i < o->nlinks; i++) {
        if ((o->links[i] >> s & 1) && !(o->links[i] & ~(placed | 1u << s))) return 0.3;
    }
    return 1;
}

/* How many rows of s a row of the placed tables goes with: all equalities
 * have to hold, but several on one column say the same. */
static double partners(const Own *o, int s, uint32_t placed) {
    int col[WAYS], n = 0;
    double least[WAYS], other = o->rows[s], all;
    for (int i = 0; i < o->nways; i++) {
        const Way *w = &o->way[i];
        if (w->src != s || (w->need & ~placed)) continue;
        int j = 0;
        while (j < n && col[j] != w->col) j++;
        if (w->col < 0) {
            if (w->matches < other) other = w->matches;
        } else if (j == n) {
            col[n] = w->col;
            least[n++] = w->matches;
        } else if (w->matches < least[j]) {
            least[j] = w->matches;
        }
    }
    all = n ? o->rows[s] : other;
    for (int j = 0; j < n && all > 0; j++) all *= least[j] / o->rows[s];
    return all < other ? all : other;
}

static double cost(const Own *o, const int *at, double *out_rows) {
    uint32_t placed = 1u << at[0];
    double rows = o->first[at[0]], ns = o->start[at[0]];
    for (int L = 1; L < o->n; L++) {
        const int s = at[L];
        const double read = rows * o->rows[s], test = o->test[s];
        double best = read * 8 + 20 * o->rows[s] + 10 * read * o->pass[s], out = read * o->pass[s] * cross_share(o, s, placed); /* (scanned again and again) */
        bool found = false;
        for (int i = 0; i < o->nways; i++) {
            const Way *w = &o->way[i];
            if (w->src != s || (w->need & ~placed)) continue;
            const double m = rows * w->matches, tested = test >= SLOW_NS && m > o->rows[s] && !o->sc->sl->src[s].t->fts ? o->rows[s] : m;
            const double c = w->setup + rows * w->look + m * (30 + miss(o->rows[s])) + tested * test;
            if (!found || c < best) best = c;
            found = true;
        }
        if (found) {
            const double all = rows * partners(o, s, placed), pass = L == 1 ? o->pass[s] * o->again[at[0]] : o->pass[s];
            out = pass < 1 ? all * pass : all; /* (they hold here already) */
        }
        ns += best;
        rows = o->sc->fills[s] && out < rows ? rows : out;
        placed |= 1u << s;
    }
    if (out_rows) *out_rows = rows;
    ns += rows * 25;
    const int enough = o->sc->enough;
    if (enough && rows > enough) { /* (the first rows will do: EXISTS; they may come late, though) */
        const double most = (double)enough * EARLY, all = o->before_any[at[0]];
        ns = all + (ns - all) * enough / (rows < most ? rows : most);
    }
    return ns;
}

static void try_all(const Own *o, int *at, int L, uint32_t placed, double *least, int *best) {
    if (L == o->n) {
        const double c = cost(o, at, NULL);
        if (c < *least) {
            *least = c;
            memcpy(best, at, sizeof(int) * (size_t)o->n);
        }
        return;
    }
    for (int s = 0; s < o->n; s++) {
        if ((placed >> s & 1) || (o->before[s] & ~placed)) continue;
        at[L] = s;
        try_all(o, at, L + 1, placed | 1u << s, least, best);
    }
}

/* Can an index on a column find the rows of source s for WHERE's constants? */
static bool found_by(const Scan *sc, int s, const Expr *own) {
    if (!own) return false;
    if (own->kind == EX_BINARY && own->op == OP_AND) return found_by(sc, s, own->a) || found_by(sc, s, own->b);
    const Table *t = sc->sl->src[s].t;
    const Expr *c = own->kind == EX_BETWEEN || own->kind == EX_IN || (own->kind == EX_BINARY && own->b->konst) ? own->a
                    : own->kind == EX_BINARY ? own->b : NULL;
    if (!c || own->negated || c->kind != EX_COLUMN || c->depth || (own->kind == EX_BINARY && (own->op == OP_NE || own->op > OP_GE || own->op < OP_EQ))) return false;
    return c->col < 0 || c->col == t->ipk || colidx_covers(t, c->col); /* (rebased: as in a query of s alone) */
}

/* The conditions on source s alone, those that follow from others (more:
 * Scan.derived; sets: x IN (SELECT …), too) among them, as a scan of s by
 * itself reads them. */
static const Expr *all_own(const Scan *sc, int s, const Expr *own, const Expr *more, bool sets) {
    if (!more || (more->sub && !sets)) return own;
    if (more->kind == EX_BINARY && more->op == OP_AND) return all_own(sc, s, all_own(sc, s, own, more->a, sets), more->b, sets);
    if (sc->fills[s] || !access_alone_term(sc->sl, s, more)) return own;
    const Expr *e = access_rebased(sc->ctx->arena, more, &sc->sl->src[s]);
    if (!own) return e;
    Expr *both = arena_alloc(sc->ctx->arena, sizeof *both);
    *both = (Expr){.kind = EX_BINARY, .op = OP_AND, .a = (Expr *)own, .b = (Expr *)e};
    return both;
}

/* How many rows of source s an index finds for its conditions all: -1 if
 * none does. */
static double found_first(Scan *sc, int s, const Expr *all) {
    if (!found_by(sc, s, all)) return -1;
    Arena *a = sc->ctx->arena;
    Source *src = arena_alloc(a, sizeof *src);
    *src = sc->sl->src[s];
    src->base = 0;
    SourceList *one = arena_alloc(a, sizeof *one);
    *one = (SourceList){.src = src, .n = 1, .width = src->t->ncols + 1};
    EvalCtx *ctx = arena_alloc(a, sizeof *ctx);
    *ctx = *sc->ctx;
    Scan *x = arena_alloc(a, sizeof *x);
    scan_init(x, one, &sc->items[s], ctx);
    x->cap_kept = true; /* (no search by a distance now) */
    Db *db = ctx->db;
    const __typeof__(db->plan) plan = db->plan;
    db->plan = NULL; /* (not what is done) */
    scan_narrow(x, all);
    db->plan = plan;
    if (x->failed || !x->narrowed) return -1;
    return x->ix ? (double)x->ix_n : (double)(x->end - x->next);
}

/* What testing a row by the copies of the columns takes, ns: a term on
 * numbers first, if there is one, else one that asks a set; 0: neither. */
static double copies_ns(const Scan *sc, const Table *t, const Expr *own) {
    NumTerm nt[8];
    bool every;
    if (!own || t->rows.len < COPIED || !colcache_on()) return 0;
    if (own->kind == EX_BINARY && own->op == OP_AND) {
        const double a = copies_ns(sc, t, own->a), b = copies_ns(sc, t, own->b);
        return !a || (b && b < a) ? b : a;
    }
    if (own->sub) return own->kind == EX_IN && !own->rown && own->a->kind == EX_COLUMN && own->a->aff == AFF_INTEGER ? 12 : 0; /* (its values are not listed for this) */
    return colcache_terms(sc->ctx, own, t, 0, nt, 8, &every) > 0 ? 4 : 0;
}

/* What a scan of all rows of t for the conditions takes, ns, but for the rows that pass. */
static double scan_ns(const Scan *sc, const Table *t, const Expr *own) {
    const double copies = copies_ns(sc, t, own);
    return (double)t->rows.len * (!own ? 12 : copies ? copies : 37 + eval_ns(own));
}

/* Does a term of own ask for one value of a column, another one for each row
 * of the query around it? Such a column gets an index of our own. */
static bool asks_value(const Expr *own) {
    if (!own || own->kind != EX_BINARY) return false;
    if (own->op == OP_AND) return asks_value(own->a) || asks_value(own->b);
    if (own->op != OP_EQ || own->coll || own->a->konst || own->b->konst) return false;
    return (own->a->kind == EX_COLUMN && !own->a->depth && narrow_fixed(own->b)) || (own->b->kind == EX_COLUMN && !own->b->depth && narrow_fixed(own->a));
}

/* What it takes to find the rows that WHERE wants near to something through a
 * vector index, ns (INFINITY: not so). */
static double near_ns(const Scan *sc, int s, const Expr *all, double *found) {
    Source src = sc->sl->src[s];
    src.base = 0;
    if (!all || (sc->may_stop && !sc->enough)) return INFINITY;
    return near_search_ns(sc->ctx, &src, all, found);
}

/* What it takes to read source s first. */
static void read_first(Own *o, Scan *sc, int s, const Expr *own) {
    const double n = o->rows[s];
    const Expr *all = all_own(sc, s, own, sc->derived, o->sets);
    double found = found_first(sc, s, all);
    o->first[s] = n * (all == own ? o->pass[s] : own_passing(sc, sc->sl->src[s].t, all));
    const bool again = found < 0 && n >= AGAIN && sc->ctx->sel && sc->ctx->sel->correlated && asks_value(all);
    if (again) found = o->first[s];
    const bool exact = found >= 0 && !(all->kind == EX_BINARY && all->op == OP_AND); /* (all the conditions there are: counted) */
    if (found >= 0 && (exact || found < o->first[s])) o->first[s] = found;
    o->again[s] = all != own && o->first[s] > 0 && n * o->pass[s] > o->first[s] ? n * o->pass[s] / o->first[s] : 1;
    const double by_near = near_ns(sc, s, all, &o->first[s]);
    const bool copies = copies_ns(sc, sc->sl->src[s].t, all) > 0;
    o->start[s] = found >= 0 ? (again ? 2000 : 200) + found * (10 + miss(n) + o->test[s]) : scan_ns(sc, sc->sl->src[s].t, all) + (copies ? 20 * o->first[s] : 0);
    if (by_near < o->start[s]) o->start[s] = by_near;
    if (found >= 0 || by_near < INFINITY) o->before_any[s] = o->start[s]; /* (all of them are found at first) */
}

/* Does w bound a rowid or an indexed column by other tables' values? How
 * many rows such a range has (joinrange.c) is not known here. */
static bool by_range(const Scan *sc, const Expr *w) {
    const bool between = w->kind == EX_BETWEEN && !w->negated;
    if (!between && !(w->kind == EX_BINARY && w->op >= OP_LT && w->op <= OP_GE)) return false;
    const uint32_t all = access_reads(sc->sl, w);
    if (!(all & (all - 1))) return false;
    const Expr *part[3] = {w->a, w->b, between ? w->c : NULL};
    for (int i = 0; i < 3; i++) {
        const int s = part[i] && part[i]->kind == EX_COLUMN && !part[i]->depth ? access_src_of_col(sc->sl, part[i]->col) : -1;
        if (s < 0) continue;
        const Table *t = sc->sl->src[s].t;
        const int c = access_level_col(sc->sl, s, part[i]);
        if (between || c == t->ncols || c == t->ipk || colidx_covers(t, c)) return true;
    }
    return false;
}

/* What the loops ord cost, ns, that give `rows` rows, when only the first ones
 * by a column of the outermost table are wanted: they stop early, or few of
 * its rows lead (lead.c). */
static double first_cost(const Own *o, const int *ord, double ns, double rows) {
    const Scan *sc = o->sc;
    const Table *t = sc->sl->src[ord[0]].t;
    const int c = sc->sorts_most && sc->sorts_by ? access_level_col(sc->sl, ord[0], sc->sorts_by) : -1;
    if (c < 0) return ns;
    const bool walks = c == t->ncols || c == t->ipk || colidx_covers(t, c);
    const double part = (walks ? 1.5 : 8) * (double)sc->sorts_most / (rows > 1 ? rows : 1);
    return part < 1 ? ns * part + (walks ? 0 : 10 * o->rows[ord[0]]) : ns;
}

/* Can the tables' sizes say what the loops cost? */
static bool plain_tables(const Scan *sc) {
    const SourceList *sl = sc->sl;
    if (sl->n < 2 || sl->n > TABLES || sc->rj || sc->first || !sc->terms) return false;
    for (int s = 0; s < sl->n; s++) {
        const Table *t = sl->src[s].t;
        if (t->stream || t->gen || t->origin || t->partial || sl->src[s].lateral || sc->items[s].indexed_by) return false;
        if (sc->items[s].join == JOIN_CROSS && !sc->items[s].comma) return false; /* (the way to fix an order) */
    }
    return true;
}

/* If a table's other conditions let few rows through, which are found soon,
 * subqueries hardly run. */
static bool sets_count(const Scan *sc) {
    enum { SOON = 500000 }; /* ns */
    for (int s = 0; s < sc->sl->n; s++) {
        const Table *t = sc->sl->src[s].t;
        const Expr *plain = access_own_plain(sc, s);
        if (!plain || own_passing(sc, t, plain) * (double)t->rows.len > FEW) continue;
        if (found_by(sc, s, plain) || scan_ns(sc, t, plain) < SOON) return false;
    }
    return true;
}

/* `t MATCH constant` w finds t's rows, or tests each that is found another
 * way (its words are read, and its rank worked out then). */
static bool keyword_table(Own *o, Scan *sc, const Expr *w, int from) {
    const int s = w->a && w->a->kind == EX_COLUMN && !w->a->depth ? access_src_of_col(sc->sl, w->a->col) : -1;
    if (s < 0 || !sc->sl->src[s].t->fts || !w->fts || !w->b || !expr_fixed(w->b) || sc->fills[from] || sc->fills[s]) return false;
    const double n = fts_rows_about(sc->ctx, w);
    o->first[s] = n;
    o->start[s] = o->before_any[s] = 50000 + 12 * n;
    o->pass[s] = n / (o->rows[s] + 1);
    o->test[s] = 2500;
    return true;
}

/* The tables' rows and the ways to find them; false: something that has a
 * way of its own (joinloops.c). */
/* subs: conditions with subqueries that run for each row of a table count, too. */
/* a.k = b.k and b.k = c.k: a by c, too (joinplan.c derive_equal). */
static void derived_ways(Own *o, const Expr *w) {
    if (!w || w->kind != EX_BINARY) return;
    if (w->op == OP_AND) {
        derived_ways(o, w->a);
        derived_ways(o, w->b);
    } else if (w->op == OP_EQ && !w->a->konst && !w->b->konst) {
        add_way(o, w->a, w->b, w);
        add_way(o, w->b, w->a, w);
    }
}

static bool measure(Own *o, Scan *sc, bool sets, bool subs) {
    const SourceList *sl = sc->sl;
    const int n = sl->n;
    *o = (Own){.sc = sc, .n = n, .sets = sets};
    for (int s = 0; s < n; s++) {
        const Table *t = sl->src[s].t;
        const Expr *own = t->fts ? NULL : access_own_terms(sc, s); /* (keyword_table) */
        o->rows[s] = (double)t->rows.len;
        o->pass[s] = own_passing(sc, t, own);
        o->test[s] = eval_ns(own);
        read_first(o, sc, s, sets || t->fts ? own : access_own_plain(sc, s));
        o->before[s] = sc->fills[s] ? (1u << s) - 1 : 0;
    }
    const Expr *w;
    int from;
    for (int i = 0; access_term(sc, i, &w, &from); i++) {
        if (w->kind == EX_MATCH) {
            if (!keyword_table(o, sc, w, from)) return false;
            continue;
        }
        if (by_range(sc, w)) return false;
        const uint32_t reads = access_reads(sl, w);
        if ((reads & (reads - 1)) && o->nlinks < LINKS) o->links[o->nlinks++] = reads;
        const int of = subs && !sc->fills[from] ? early_sub_source(sc, w) : -1;
        if (of >= 0 && !sc->fills[of]) { /* (what they take, and let through, is not tried) */
            o->start[of] += o->first[of] * SUB_NS;
            o->first[of] *= SUB_PASS;
            o->test[of] += SUB_NS * o->pass[of];
            o->pass[of] *= SUB_PASS;
        }
        for (int s = 0; s < n; s++) {
            if (near_level_needs(sc, s, w)) return false;
        }
        const bool sides = w->kind == EX_IN || (w->kind == EX_BINARY && w->op == OP_OR);
        if (w->konst || (!sides && (w->kind != EX_BINARY || w->op != OP_EQ))) continue;
        const int was = o->nways;
        for (int s = 0; s < n && sides; s++) {
            Way x = {.src = s};
            if (way_by(o, s, w, &x) && o->nways < WAYS) o->way[o->nways++] = x;
        }
        if (!sides) {
            add_way(o, w->a, w->b, w);
            add_way(o, w->b, w->a, w);
        }
        for (int j = was; j < o->nways; j++) { /* (WHERE finds no rows of a LEFT JOIN's table, its ON none of the others) */
            if (sc->fills[from] ? o->way[j].src != from : sc->fills[o->way[j].src]) o->way[j--] = o->way[--o->nways];
        }
    }
    derived_ways(o, sc->derived);
    return true;
}

static double least_of(EvalCtx *ctx, const Select *s, const SourceList *sl, int src, double *rows, double *own);

double own_least(EvalCtx *ctx, const Select *s, const SourceList *sl, int src, double *rows, double *own) {
    const Value *row = ctx->row; /* (another scan's) */
    const int64_t rowid = ctx->rowid;
    const double ns = least_of(ctx, s, sl, src, rows, own);
    ctx->row = row;
    ctx->rowid = rowid;
    return ns;
}

/* … and the best order for them. Where the query runs again and again the
 * sets count after all if few rows have many partners. */
static bool best_order(Own *o, Scan *sc, bool sets, bool subs, int *best, double *least) {
    int at[TABLES];
    for (;;) {
        if (!measure(o, sc, sets, subs)) return false;
        *least = INFINITY;
        try_all(o, at, 0, 0, least, best);
        if (sets || !sc->ctx->sel || !sc->ctx->sel->correlated || *least <= SETS_NS) return true;
        sets = true;
    }
}

static double least_of(EvalCtx *ctx, const Select *s, const SourceList *sl, int src, double *rows, double *own) {
    Scan sc;
    Own o;
    int best[TABLES];
    double least;
    scan_init(&sc, sl, s->from, ctx);
    if (sc.failed || !access_reorders(&sc)) return INFINITY;
    access_drop_fills(&sc, s->where);
    access_terms(&sc, s->where);
    access_derive(&sc, NULL);
    if (!plain_tables(&sc) || !best_order(&o, &sc, sets_count(&sc), false, best, &least)) return INFINITY;
    *own = sl->src[src].t->fts ? o.first[src] : o.rows[src] * o.pass[src];
    cost(&o, best, rows);
    return least;
}

bool own_order(Scan *sc, int *ord) {
    const SourceList *sl = sc->sl;
    const int n = sl->n;
    size_t all = 0;
    if (!plain_tables(sc)) return false;
    for (int s = 0; s < n; s++) all += sl->src[s].t->rows.len;
    if (all < OWN_ROWS) return false;
    const bool free = own_order_free(sc);
    /* (of large tables equal rows may come in any order: covering.c. The
     * usual loops stop early or have found few rows unless a condition on
     * a table inside takes most of them away. A subquery's plan is kept for
     * all its runs: worth a closer look) */
    const bool again = sc->ctx->sel && sc->ctx->sel->correlated, kept = again && n > 2;
    bool inside = free;
    if (!free && (!sc->sorts || (!kept && sl->src[ord[0]].t->rows.len <= 4096))) return false;
    const bool sets = sets_count(sc);
    for (int s = 0; s < n && !inside; s++) inside = s != ord[0] && !sc->fills[s] && all_own(sc, s, access_own_terms(sc, s), sc->derived, sets || again);
    if (!inside) return false;
    const double few = found_first(sc, ord[0], all_own(sc, ord[0], sets ? access_own_terms(sc, ord[0]) : access_own_plain(sc, ord[0]), sc->derived, sets));
    if (!kept && few >= 0 && few <= (FEW < OWN_ROWS ? FEW : OWN_ROWS)) return false; /* (nothing to gain) */
    Own o;
    int best[TABLES];
    double least, rows;
    if (!best_order(&o, sc, sets, free && !again && bind_unrun(sc->ctx), best, &least)) return false;
    double now = cost(&o, ord, &rows);
    if (!free) {
        now = first_cost(&o, ord, now, rows);
        const double few = sc->sorts_most ? 2 * (double)sc->sorts_most * (sc->ctx->sel->distinct ? 4 : 1) : 2;
        if (sc->may_stop && rows > few) now *= few / rows; /* (the first ones will do) */
        least += rows * 150; /* (what sorting takes) */
    }
    /* (with a LIMIT now stands on few rows passing or not, and could be
     * much more if the sample is wrong; least could not) */
    if (!(least < now * (!free && sc->sorts_most ? 0.9 : again ? 0.85 : 0.6))) return false;
    if (!free) {
        int *was = arena_alloc(sc->ctx->arena, sizeof *was * (size_t)n);
        memcpy(was, ord, sizeof *was * (size_t)n);
        sc->sqlite_ord = was;
    }
    memcpy(ord, best, sizeof(int) * (size_t)n);
    return true;
}
