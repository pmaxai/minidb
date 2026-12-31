/* A join's conditions tested as early as they can be, as SQLite does: a
 * term of WHERE, or of an inner join's ON, once the loops have a row of
 * every table it reads (joinplan.c has the terms). A row that fails is not
 * joined with anything. The ON terms of a LEFT JOIN that read only earlier
 * tables are tested before its level starts: a false one means no rows.
 *
 * A table that is scanned again for every row of the levels before it is
 * tested by its own terms once: the second round lists the rows that pass.
 *
 * Terms with a subquery wait until the join turns out to give more rows
 * than the level they would be tested at (then they have run, so that it
 * is known what they read; before, most rows may find no partner). Those of
 * an ON count the rows that it is tested on.
 *
 * An error in a term tested early is not reported here: the term counts as
 * passed, from then on nothing holds early, and whoever tests the finished
 * row reports it. */
#include "colindex.h"
#include "exec_int.h"
#include "functions.h"
#include "narrow_int.h"
#include "util.h"

#include <string.h>

enum { TERMS = 32, LEVELS = 32, WAKE = 64 };

typedef struct Early {
    const Expr *w;
    uint32_t bit;
    int level;  /* loop level after whose row it is tested */
    int item;   /* start: the LEFT JOIN whose level it starts, else 0 */
    int usual;  /* of an inner join's ON: the level where that is tested; else -1 */
    bool where; /* of WHERE */
    const Expr *alone; /* level 0: as a scan of the outermost table by itself reads it (NULL: it needs the wide row) */
    int own;    /* it takes time and reads only this source, whose rows an inner level may find again and again: what it
                 * said of each is kept; else -1 */
    struct Known *known;
} Early;

/* What a condition said of a table's rows: 0 nothing yet, 1 passed, 2 not. */
typedef struct Known {
    int64_t first; /* the rowid at[0] is of */
    uint64_t n;
    uint8_t *at;   /* NULL: not worth it so far */
    uint64_t asked;
} Known;

struct EarlyTerms {
    bool strict;        /* an ON may give an error: WHERE's terms go first at every level, as in SQLite (it gives none then
                         * for rows that they leave out) */
    Early t[TERMS];
    int n;
    bool failed;        /* one gave an error */
    Early late[TERMS];  /* with subqueries, not tested yet */
    int nlate;
    EvalCtx *ctx;       /* for the terms alone: its row is the table's */
    uint64_t tried[LEVELS];      /* rows that did not pass at a level before any did */
    uint32_t asked;              /* … the levels whose table was asked whether any can */
    uint64_t made[LEVELS], look; /* rows per level; the next look at late at so many of the last … */
    uint64_t tested[LEVELS], look_on; /* … or of a level with an ON: rows that this was tested on */
};

/* Is e made of columns, constants, operators and functions that always
 * give the same for the same arguments? subs: subqueries are fine, too. */
static bool plain(const Expr *e, bool subs, bool *has_sub) {
    if (!e || e->konst) return true;
    if (e->win || e->agg || e->kind == EX_MATCH || e->kind == EX_FTS_AUX || e->kind == EX_STAR) return false;
    if (e->sub || e->kind == EX_SUBQUERY || e->kind == EX_EXISTS) {
        *has_sub = true;
        if (!subs || !e->sub) return false;
    }
    if (e->kind == EX_FUNC && (!e->fdef || e->fdef->nondet)) return false;
    if (!plain(e->a, subs, has_sub) || !plain(e->b, subs, has_sub) || !plain(e->c, subs, has_sub)) return false;
    for (int i = 0; i < e->nargs; i++) {
        if (!plain(e->args[i], subs, has_sub)) return false;
    }
    return true;
}

bool early_plain(const Expr *e) {
    bool sub = false;
    return plain(e, false, &sub);
}

/* Is e the distance of a VECTOR(n) column of t from something that is the same
 * for all of its rows, or from another such column? Then it is an error for
 * every row, or for none. */
static bool fits_all(const Expr *e, const Table *t) {
    if (!t || e->nargs != 2 || ascii_casecmp_n(e->name, 13, "vec_distance_", 13)) return false;
    int dims[2] = {0, 0};
    for (int i = 0; i < 2; i++) {
        const Expr *x = e->args[i];
        if (x->kind == EX_COLUMN && !x->depth && x->col >= 0 && x->col < t->ncols) dims[i] = t->cols[x->col].vec_dims;
        else if (x->konst || (x->kind == EX_SUBQUERY && !x->sub->correlated) || (x->kind == EX_COLUMN && x->depth)) dims[i] = -1;
    }
    return dims[0] && dims[1] && (dims[0] == dims[1] || dims[0] < 0 || dims[1] < 0);
}

/* Can e be an error for some row (of t alone, if not NULL) but not for others? */
static bool may_fail(const Expr *e, const Table *t) {
    static const char *const names[] = {"json", "vec", "embed", "abs"};
    if (!e || e->konst || (e->kind == EX_FUNC && fits_all(e, t))) return false;
    if (e->kind == EX_BINARY && (e->op == OP_PTR || e->op == OP_PTR2)) return true;
    for (size_t i = 0; e->kind == EX_FUNC && i < sizeof names / sizeof *names; i++) {
        const size_t n = strlen(names[i]);
        if (strlen(e->name) >= n && ascii_casecmp_n(e->name, n, names[i], n) == 0) return true;
    }
    if (may_fail(e->a, t) || may_fail(e->b, t) || may_fail(e->c, t)) return true;
    for (int i = 0; i < e->nargs; i++) {
        if (may_fail(e->args[i], t)) return true;
    }
    return false;
}

bool early_may_fail(const Expr *e, const Table *t) { return may_fail(e, t); }

/* Does e take longer than a look at what is known of a row? */
static bool takes_time(const Expr *e) {
    if (!e || e->konst) return false;
    if (e->sub || e->kind == EX_LIKE || (e->kind == EX_FUNC && e->fdef) || (e->kind == EX_BINARY && (e->op == OP_PTR || e->op == OP_PTR2 || e->op == OP_CONCAT))) return true;
    if (takes_time(e->a) || takes_time(e->b) || takes_time(e->c)) return true;
    for (int i = 0; i < e->nargs; i++) {
        if (takes_time(e->args[i])) return true;
    }
    return false;
}

/* The only source with a bit in reads, if that is one of the inner levels; else -1. */
static int only_source(const Scan *sc, uint32_t reads) {
    if (!reads || (reads & (reads - 1)) || reads == UINT32_MAX) return -1;
    const int s = __builtin_ctz(reads);
    const Table *t = s < sc->sl->n ? sc->sl->src[s].t : NULL;
    return t && (sc->ord ? sc->ord[0] : 0) != s && !t->gen && !t->stream && !sc->sl->src[s].lateral ? s : -1;
}

static bool sub_reads(const SourceList *sl, const Expr *e, uint32_t *reads);
static bool runs_again(const Expr *e);

static int level_of(const Scan *sc, int src) { return sc->lvl ? sc->lvl[src] : src; }

/* The last loop level whose table e reads (0: none). */
static int last_level(const Scan *sc, uint32_t reads) {
    int L = 0;
    for (int s = 0; s < sc->sl->n; s++) {
        if ((reads >> s & 1) && level_of(sc, s) > L) L = level_of(sc, s);
    }
    return L;
}

static bool is_col(const Scan *sc, int k, const Expr *e, int col) {
    while (e->kind == EX_COLLATE) e = e->a;
    return e->kind == EX_COLUMN && access_level_col(sc->sl, k, e) == col;
}

/* Has every row of source k that its ON lets through a value in column col? */
static bool has_value(const Scan *sc, int k, int col) {
    const Table *t = sc->sl->src[k].t;
    const Expr *w;
    int from;
    bool yes = col == t->ncols || col == t->ipk || t->cols[col].not_null;
    for (int i = 0; access_term(sc, i, &w, &from); i++) {
        if (from != k) continue;
        bool sub = false;
        if (!plain(w, false, &sub) || may_fail(w, NULL)) return false; /* (it is an error to look at them all) */
        if (w->kind == EX_BINARY && !w->rown && (w->op == OP_EQ || w->op == OP_NE || (w->op >= OP_LT && w->op <= OP_GE))) yes = yes || is_col(sc, k, w->a, col) || is_col(sc, k, w->b, col);
    }
    return yes;
}

/* LEFT JOIN b ON b.x = a.x … WHERE b.x IS NULL: the rows of a without one
 * in b. The sources whose first row that ON lets through ends the round. */
static uint64_t none_wanted(const Scan *sc) {
    uint64_t s = 0;
    const Expr *w;
    int from;
    for (int i = 0; access_term(sc, i, &w, &from); i++) {
        if (from || w->kind != EX_BINARY || w->op != OP_IS || w->b->kind != EX_LITERAL || w->b->lit.type != VT_NULL || w->a->kind != EX_COLUMN) continue;
        for (int k = 1; k < sc->sl->n; k++) {
            const int col = sc->fills[k] ? access_level_col(sc->sl, k, w->a) : -1;
            if (col >= 0 && has_value(sc, k, col)) s |= 1ull << k;
        }
    }
    return s;
}

/* a.x = b.y AND b.y IN (SELECT …): the outermost table's a.x is in that set,
 * too, or its row has no partner that is (Scan.derived; its scan may have
 * found the rows another way). */
static void add_sets(const Scan *sc, struct EarlyTerms *et, const Expr *w) {
    const int first = sc->ord ? sc->ord[0] : 0;
    if (!w) return;
    if (w->kind == EX_BINARY && w->op == OP_AND) {
        add_sets(sc, et, w->a);
        add_sets(sc, et, w->b);
    } else if (w->kind == EX_IN && w->sub && et->n < TERMS && access_alone_term(sc->sl, first, w)) {
        et->t[et->n++] = (Early){.w = w, .usual = -1, .where = true, .alone = access_rebased(sc->ctx->arena, w, &sc->sl->src[first]), .own = -1};
    }
}

static struct EarlyTerms *early_new(const Scan *sc, bool strict) {
    struct EarlyTerms *et = arena_alloc(sc->ctx->arena, sizeof *et);
    et->look = et->look_on = WAKE;
    et->strict = strict;
    return et;
}

void early_plan(Scan *sc) {
    const SourceList *sl = sc->sl;
    sc->early = NULL;
    sc->none_wanted = 0;
    sc->early_at = 0;
    sc->early_first = false;
    sc->by_early = 0;
    sc->early_more = false;
    if (sc->rj || sl->n < 2 || sl->n > LEVELS || sc->done || sc->failed) return;
    sc->none_wanted = none_wanted(sc);
    const Expr *w;
    int from;
    struct EarlyTerms *et = NULL;
    bool any = false, strict = false;
    for (int i = 0; !strict && access_term(sc, i, &w, &from); i++) strict = from && !sc->fills[from] && may_fail(w, NULL);
    for (int i = 0; access_term(sc, i, &w, &from); i++) {
        bool sub = false;
        if (!plain(w, true, &sub)) continue;
        if (sub && sc->fills[from]) continue;
        const int L = sub ? sl->n - 1 : last_level(sc, access_reads(sl, w));
        const bool start = from && sc->fills[from];
        const int usual = from ? (sc->ord && !start ? sc->on_lvl[from] : level_of(sc, from)) : sl->n - 1; /* where it is tested anyway */
        if (from && !sub && L >= usual) continue;
        if (!et) et = early_new(sc, strict);
        const int first = sc->ord ? sc->ord[0] : 0;
        const bool alone = !sub && !L && !start && access_local_to(sl, first, w);
        const int own = !from && !sub && L && takes_time(w) ? only_source(sc, access_reads(sl, w)) : -1;
        const Early e = {w, 1u << i, L, start ? from : 0, from && !start ? usual : -1, !from, alone ? access_rebased(sc->ctx->arena, w, &sl->src[first]) : NULL,
                         own, own < 0 ? NULL : arena_alloc(sc->ctx->arena, sizeof(Known))};
        if (sub) {
            et->late[et->nlate++] = e;
        } else {
            et->t[et->n++] = e;
        }
        any = any || sub || L < usual || (strict && !from) || own >= 0;
    }
    if (sc->derived && sc->ctx->sel && sc->ctx->sel->correlated) { /* (else the set may never be needed) */
        if (!et) et = early_new(sc, strict);
        const int n = et->n;
        add_sets(sc, et, sc->derived);
        any = any || et->n > n;
    }
    if (!any) return;
    et->ctx = arena_alloc(sc->ctx->arena, sizeof *et->ctx);
    *et->ctx = *sc->ctx;
    for (int i = 0; i < et->n; i++) sc->early_first |= et->t[i].alone != NULL;
    sc->early = et;
    sc->early_more = et->nlate > 0;
    sc->early_at = et->nlate ? UINT64_MAX : 0; /* (their rows are counted) */
    for (int i = 0; i < et->n; i++) sc->early_at |= et->t[i].alone ? 0 : 1ull << et->t[i].level;
}

/* False: w is false or NULL for the current rows (ctx: sc's, or that of the
 * terms alone). */
static bool holds(Scan *sc, EvalCtx *ctx, const Early *e, const Expr *w) {
    Value v;
    TermArena was;
    const bool apart = access_term_makes(sc, e->bit);
    if (apart) was = term_arena_begin(ctx);
    const bool ok = eval_quiet(ctx, w, &v), yes = ok && value_truth(v) == 1;
    if (apart) term_arena_end(ctx, was);
    if (!ok) sc->early->failed = true;
    return !ok || yes;
}

/* The place of row r's answer; NULL: not kept. */
static uint8_t *answer_of(const Scan *sc, const Early *e, const Row *r) {
    enum { FEW = 64, SPREAD = 4 };
    Known *k = e->known;
    if (!k->at) {
        Table *t = sc->sl->src[e->own].t;
        const size_t n = t->rows.len;
        if (++k->asked < FEW || k->asked * 64 < n || k->n == UINT64_MAX) return NULL;
        k->first = t->rows.items[0]->rowid;
        const uint64_t range = (uint64_t)t->rows.items[n - 1]->rowid - (uint64_t)k->first + 1;
        k->n = colidx_rowid_ordered(t) && range && range <= n * SPREAD + 1024 ? range : UINT64_MAX;
        if (k->n == UINT64_MAX) return NULL;
        k->at = arena_alloc(sc->ctx->arena, (size_t)range);
    }
    const uint64_t i = (uint64_t)r->rowid - (uint64_t)k->first;
    return i < k->n ? &k->at[i] : NULL;
}

/* holds() for e at its level, whose current row is r (NULL: none). */
static bool holds_now(Scan *sc, const Early *e, const Row *r) {
    uint8_t *at = e->own >= 0 && r ? answer_of(sc, e, r) : NULL;
    if (at && *at) return *at == 1;
    const bool ok = holds(sc, sc->ctx, e, e->w);
    if (at && !sc->early->failed) *at = ok ? 1 : 2;
    return ok;
}

/* e passed: it holds from now on, as every row of its level is tested. */
static void passed(Scan *sc, const Early *e) {
    sc->by_early = sc->early->failed ? 0 : sc->by_early | e->bit;
}

bool early_row(Scan *sc, const Row *r) {
    struct EarlyTerms *et = sc->early;
    const uint32_t found = access_held_found(sc);
    et->ctx->row = r->vals;
    et->ctx->rowid = r->rowid;
    for (int i = 0; i < et->n; i++) {
        const Early *e = &et->t[i];
        if (!e->alone || (found & e->bit)) continue;
        if (!holds(sc, et->ctx, e, e->alone)) return false;
        passed(sc, e);
    }
    return true;
}

/* The terms of WHERE that level L completes, before its ON. */
bool early_where(Scan *sc, int L, const Row *r) {
    struct EarlyTerms *et = sc->early;
    if (!et->strict || !L) return true;
    const uint32_t found = access_held_found(sc);
    for (int i = 0; i < et->n; i++) {
        const Early *e = &et->t[i];
        if (e->level != L || !e->where || (found & e->bit)) continue;
        if (!holds_now(sc, e, r)) return false;
        passed(sc, e);
    }
    return true;
}

/* After so many rows of level L that did not pass: can none, by what it is
 * asked of its table alone? Then the join has no rows. (The planner begins
 * with such a table, unless it does not see the condition: what the sides of
 * an OR have in common, as SQLite.) */
static bool none_can(Scan *sc, int L) {
    enum { MANY = 4096 };
    struct EarlyTerms *et = sc->early;
    const int k = sc->ord ? sc->ord[L] : L;
    const Table *t = sc->sl->src[k].t;
    if (++et->tried[L] < MANY || et->tried[L] < t->rows.len || (et->asked >> L & 1)) return false;
    et->asked |= 1u << L;
    if (sc->fills[k] || t->gen || t->stream || sc->sl->src[k].lateral || et->strict) return false;
    const Expr *own = access_own_plain(sc, k);
    if (!own || !early_plain(own) || may_fail(own, t)) return false;
    for (size_t i = 0; i < t->rows.len; i++) {
        Value v;
        et->ctx->row = t->rows.items[i]->vals;
        et->ctx->rowid = t->rows.items[i]->rowid;
        if (!eval_quiet(et->ctx, own, &v) || value_truth(v) == 1) return false;
    }
    return true;
}

bool early_pass(Scan *sc, int L, const Row *r) {
    struct EarlyTerms *et = sc->early;
    const uint32_t found = access_held_found(sc);
    const bool where = !et->strict || !L || sc->fills[sc->ord ? sc->ord[L] : L]; /* (else early_where has been here) */
    for (int i = 0; i < et->n; i++) {
        const Early *e = &et->t[i];
        if (e->level != L || (e->where && !where) || e->item || e->alone || (found & e->bit)) continue;
        if (!holds_now(sc, e, r)) {
            if (!et->made[L]) sc->hopeless = none_can(sc, L);
            return false;
        }
        passed(sc, e);
    }
    et->made[L]++;
    return true;
}

bool early_start(Scan *sc, int k) {
    struct EarlyTerms *et = sc->early;
    for (int i = 0; i < et->n; i++) {
        if (et->t[i].item != k || !k) continue;
        if (!holds(sc, sc->ctx, &et->t[i], et->t[i].w)) return false;
        passed(sc, &et->t[i]);
    }
    return true;
}

int early_sub_source(const Scan *sc, const Expr *w) {
    uint32_t reads = 0;
    if (!runs_again(w) || !sub_reads(sc->sl, w, &reads) || !reads || (reads & (reads - 1))) return -1;
    return __builtin_ctz(reads);
}

/* The tables a term with subqueries reads; false: not known (yet). */
static bool sub_reads(const SourceList *sl, const Expr *e, uint32_t *reads) {
    if (!e) return true;
    if (e->sub) {
        if (e->sub->no_memo) return false;
        for (int i = 0; e->sub->correlated && i < e->sub->nouter; i++) {
            const Expr *c = e->sub->outer[i];
            if (c->depth) continue;
            const int s = access_src_of_col(sl, c->col);
            if (s < 0) return false;
            *reads |= 1u << s;
        }
        if (e->sub->correlated && !e->sub->nouter) return false;
    } else if (e->kind == EX_COLUMN && e->depth == 0) {
        const int s = access_src_of_col(sl, e->col);
        if (s < 0) return false;
        *reads |= 1u << s;
    }
    if (!sub_reads(sl, e->a, reads) || !sub_reads(sl, e->b, reads) || !sub_reads(sl, e->c, reads)) return false;
    for (int i = 0; i < e->nargs; i++) {
        if (!sub_reads(sl, e->args[i], reads)) return false;
    }
    return true;
}

/* Is some subquery in e run again for other rows? */
static bool runs_again(const Expr *e) {
    if (!e) return false;
    if (e->sub && e->sub->correlated) return true;
    if (runs_again(e->a) || runs_again(e->b) || runs_again(e->c)) return true;
    for (int i = 0; i < e->nargs; i++) {
        if (runs_again(e->args[i])) return true;
    }
    return false;
}

/* So many rows of the level where e could be tested to so many where it is
 * tested now: is that worth it? As many are, if it is a look into the set
 * that its subquery gave, or if later rows have no way to be fewer. */
static bool worth(const Scan *sc, const Early *e, uint64_t early, uint64_t late) {
    if (early * 2 <= late) return true;
    if (e->usual < 0) {
        bool stay = true;
        for (int L = e->level + 1; L < sc->sl->n && stay; L++) stay = sc->fills[sc->ord ? sc->ord[L] : L];
        if (stay) return true;
    }
    return early <= late + late / 4 && !runs_again(e->w);
}

/* Which of the terms with subqueries are tested early from now on? */
static bool look(Scan *sc) {
    struct EarlyTerms *et = sc->early;
    const int last = sc->sl->n - 1;
    if (!bind_unrun(sc->ctx)) return false;
    int m = 0;
    for (int i = 0; i < et->nlate; i++) {
        Early e = et->late[i];
        uint32_t reads = 0;
        if (!sub_reads(sc->sl, e.w, &reads)) continue; /* (never) */
        e.level = last_level(sc, reads);
        const uint64_t there = e.usual < 0 ? et->made[last] : et->tested[e.usual];
        const Db *db = sc->ctx->db;
        const int own = e.where && e.level && runs_again(e.w) && !(db && db->changing) ? only_source(sc, reads) : -1;
        const bool often = own >= 0 && there * 4 >= sc->sl->src[own].t->rows.len;
        if (often) {
            e.own = own;
            e.known = arena_alloc(sc->ctx->arena, sizeof *e.known);
        }
        if (e.level >= (e.usual < 0 ? last : e.usual) && !often) {
            if (own >= 0) et->late[m++] = e; /* (rows of a small table may come again and again) */
            continue;
        }
        if (there < WAKE || (!often && !worth(sc, &e, et->made[e.level], there))) {
            et->late[m++] = e; /* (not worth it so far) */
            continue;
        }
        const int first = sc->ord ? sc->ord[0] : 0;
        if (!e.level && e.usual < 0 && e.w->kind == EX_IN && !e.w->rown && e.w->sub && narrow_sub_fixed(e.w->sub) && access_local_to(sc->sl, first, e.w->a)) {
            e.alone = access_rebased(sc->ctx->arena, e.w, &sc->sl->src[first]);
            sc->early_first = true;
        }
        et->t[et->n++] = e; /* (from the next row of its level on) */
    }
    et->nlate = m;
    sc->early_more = m > 0;
    if (m) return true;
    sc->early_at = 0;
    for (int i = 0; i < et->n; i++) sc->early_at |= et->t[i].alone ? 0 : 1ull << et->t[i].level;
    return true;
}

bool early_look(Scan *sc) {
    struct EarlyTerms *et = sc->early;
    if (et->made[sc->sl->n - 1] < et->look) return true;
    et->look *= 4;
    return look(sc);
}

bool early_tests(Scan *sc, int L) {
    struct EarlyTerms *et = sc->early;
    if (++et->tested[L] < et->look_on) return true;
    et->look_on *= 4;
    return look(sc);
}

uint32_t early_own(const Scan *sc, int k) {
    const Expr *w;
    int from;
    uint32_t own = 0;
    const uint32_t only = 1u << k;
    if (sc->rj || sc->sl->n > LEVELS) return 0;
    for (int i = 0; access_term(sc, i, &w, &from); i++) {
        bool sub = false;
        const bool of_k = from == k || !(sc->fills[k] || sc->fills[from]); /* (WHERE is no condition on a LEFT JOIN's rows) */
        if (of_k && plain(w, false, &sub) && !w->konst && access_reads(sc->sl, w) == only) own |= 1u << i;
    }
    return own;
}

const uint32_t *early_list(Scan *sc, int k, uint32_t terms, const uint32_t *order, size_t *n) {
    const Table *t = sc->sl->src[k].t;
    EvalCtx *ctx = sc->ctx;
    uint32_t *list = arena_alloc_raw(ctx->arena, sizeof *list * (t->rows.len + 1));
    DbError *was = ctx->err, scratch = {0};
    ctx->err = &scratch;
    bool ok = true;
    size_t m = 0;
    for (size_t i = 0; i < t->rows.len && ok; i++) {
        const uint32_t p = order ? order[i] : (uint32_t)i;
        const Expr *w;
        int from;
        bool pass = true;
        scan_fill(sc, k, t->rows.items[p]);
        for (int j = 0; pass && ok && access_term(sc, j, &w, &from); j++) {
            if (!(terms >> j & 1)) continue;
            ok = eval_test(ctx, w, false, &pass);
            pass = pass && ok;
        }
        if (pass) list[m++] = p;
    }
    ctx->err = was;
    *n = m;
    return ok ? list : NULL;
}
