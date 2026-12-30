/* Copies of expressions' values: see computed.h. */
#include "computed.h"

#include <stdlib.h>
#include <string.h>

#include "colcache_int.h"
#include "bigmem.h"
#include "exec_int.h"
#include "func_json.h"
#include "functions.h"
#include "methods.h"
#include "util.h"

struct ComputedRun {
    Arena keep, values; /* the tree and what it keeps; a value and what it took */
    ArenaMark start;
    EvalCtx ctx;
    DbError err;
    Expr *e;
};

struct Computed {
    ComputedRun *run;
    uint64_t hash;
    uint64_t used; /* CacheSet.computed_uses then */
    const Db *db;  /* the run of a query it was made for, */
    uint64_t run_nr;
    bool again;    /* … and asked for by another */
    /* Of its values so far (atomic): there was one that is neither a number
     * nor NULL; and one that is no text either that its key tells (of
     * at most 16 bytes) */
    bool others, longer;
};

/* ---- which expressions ---- */

/* Is e's value that of its columns alone, and cheap to have again? *costly:
 * something in it takes longer than arithmetic. */
static bool suits(const Expr *e, const Table *t, bool *costly) {
    if (!e) return true;
    if (e->sub || e->win || e->agg || e->agg_filter || e->nagg_order || e->clock || (e->dim && (e->dim->hits || e->dim->of))) return false;
    switch (e->kind) {
    case EX_LITERAL: return e->lit.type != VT_VECTOR && ((e->lit.type != VT_TEXT && e->lit.type != VT_BLOB) || e->lit.n <= 256);
    case EX_COLUMN: return e->depth == 0 && e->col >= 0 && e->col < t->ncols && t->cols[e->col].vec_dims <= 0;
    case EX_FUNC:
        if (!e->fdef || e->fdef->nondet || e->star_arg || strncmp(e->fdef->name, "vec", 3) == 0 || strcmp(e->fdef->name, "embed") == 0) return false;
        *costly = true;
        break;
    case EX_LIKE: case EX_CAST: case EX_CASE: case EX_LOOKUP: *costly = true; break;
    case EX_BINARY: *costly = *costly || e->op == OP_CONCAT || e->op == OP_PTR || e->op == OP_PTR2; break;
    case EX_UNARY: case EX_COLLATE: case EX_BETWEEN: case EX_IN: case EX_ROW: case EX_ROWCMP: break;
    default: return false;
    }
    if (!suits(e->a, t, costly) || !suits(e->b, t, costly) || !suits(e->c, t, costly)) return false;
    for (int i = 0; i < e->nargs; i++) {
        if (!suits(e->args[i], t, costly)) return false;
    }
    return true;
}

static bool reads_column(const Expr *e) {
    if (!e || e->konst) return false;
    if (e->kind == EX_COLUMN || reads_column(e->a) || reads_column(e->b) || reads_column(e->c)) return true;
    for (int i = 0; i < e->nargs; i++) {
        if (reads_column(e->args[i])) return true;
    }
    return false;
}

/* ---- the same expression ---- */

static bool same_literal(const Value *x, const Value *y) {
    if (x->type != y->type) return false;
    switch (x->type) {
    case VT_NULL: return true;
    case VT_INT: return x->u.i == y->u.i;
    case VT_REAL: return memcmp(&x->u.r, &y->u.r, sizeof x->u.r) == 0;
    default: return x->n == y->n && (!x->n || memcmp(x->u.s, y->u.s, x->n) == 0);
    }
}

static bool same_expr(const Expr *x, const Expr *y) {
    if (!x || !y) return x == y;
    if (x->kind != y->kind || x->op != y->op || x->negated != y->negated || x->glob != y->glob || x->cast_aff != y->cast_aff || x->nargs != y->nargs || x->distinct != y->distinct ||
        x->rown != y->rown || x->col != y->col || x->aff != y->aff || x->coll != y->coll || x->coll_lo != y->coll_lo || x->coll_hi != y->coll_hi || x->fdef != y->fdef || !dim_same(x->dim, y->dim)) return false;
    if (x->kind == EX_LITERAL && !same_literal(&x->lit, &y->lit)) return false;
    if (!same_expr(x->a, y->a) || !same_expr(x->b, y->b) || !same_expr(x->c, y->c)) return false;
    for (int i = 0; i < x->nargs; i++) {
        if (!same_expr(x->args[i], y->args[i])) return false;
    }
    return true;
}

static uint64_t mix(uint64_t h, uint64_t x) { return (h ^ x) * 0x9e3779b97f4a7c15ull ^ (h >> 29); }

static uint64_t hash_expr(uint64_t h, const Expr *e) {
    if (!e) return mix(h, 7);
    h = mix(mix(mix(h, (uint64_t)e->kind << 16 | (uint64_t)e->op << 1 | e->negated), (uint64_t)(uint32_t)e->col), (uint64_t)(uintptr_t)e->fdef);
    if (e->kind == EX_LITERAL) {
        if (e->lit.type == VT_TEXT || e->lit.type == VT_BLOB) {
            for (uint32_t i = 0; i < e->lit.n; i++) h = mix(h, (uint8_t)e->lit.u.s[i]);
        } else if (e->lit.type != VT_NULL) {
            uint64_t x;
            memcpy(&x, &e->lit.u, sizeof x);
            h = mix(h, x);
        }
        h = mix(h, e->lit.type);
    }
    if (e->dim) h = mix(mix(mix(h, e->dim->birth), e->dim->version), (uint64_t)(uint32_t)e->dim->col << 32 | (uint32_t)e->dim->by);
    h = hash_expr(hash_expr(hash_expr(h, e->a), e->b), e->c);
    for (int i = 0; i < e->nargs; i++) h = hash_expr(h, e->args[i]);
    return h;
}

/* ---- working it out ---- */

/* May e be JSON, which a mark on its text says that goes with the row (and is
 * the thread's own)? */
static bool json_in(const Expr *e) {
    if (!e) return false;
    if (e->kind == EX_FUNC && e->name && ascii_casecmp_n(e->name, 4, "json", 4) == 0) return true;
    if (json_in(e->a) || json_in(e->b) || json_in(e->c)) return true;
    for (int i = 0; i < e->nargs; i++) {
        if (json_in(e->args[i])) return true;
    }
    return false;
}

/* A bound tree (that suits) in an arena that outlives its statement. */
static Expr *tree_copy(Arena *a, const Expr *e) {
    if (!e) return NULL;
    Expr *o = arena_alloc(a, sizeof *o);
    *o = *e;
    if (e->kind == EX_LITERAL) o->lit = value_copy(a, e->lit);
    o->name = e->name ? arena_strndup(a, e->name, strlen(e->name)) : NULL;
    o->table = o->as = NULL;
    if (e->dim) { /* (used only while its table is as it is now: dim_same) */
        DimRef *d = arena_alloc(a, sizeof *d);
        *d = *e->dim;
        o->dim = d;
    }
    o->a = tree_copy(a, e->a);
    o->b = tree_copy(a, e->b);
    o->c = tree_copy(a, e->c);
    o->args = arena_alloc(a, sizeof *o->args * ((size_t)e->nargs + 1));
    for (int i = 0; i < e->nargs; i++) o->args[i] = tree_copy(a, e->args[i]);
    o->cache = e->cache && !json_in(e) ? &o->cache_store : NULL; /* (a value that is kept would lose its mark) */
    o->cache_store = (struct ExprCache){0};
    o->in = e->in ? arena_alloc(a, sizeof *o->in) : NULL;
    if (e->kind == EX_FUNC) o->pure = PURE_INDEX; /* ('now' is an error) */
    return o;
}

static ComputedRun *run_new(const Expr *e) {
    ComputedRun *r = xcalloc(1, sizeof *r);
    arena_init(&r->keep, 0);
    arena_init(&r->values, 0);
    arena_alloc(&r->values, 16); /* (a block that stays) */
    r->start = arena_mark(&r->values);
    r->e = tree_copy(&r->keep, e);
    r->e->json_own = true;
    r->ctx = (EvalCtx){.arena = &r->values, .keep = &r->keep, .err = &r->err};
    return r;
}

ComputedRun *computed_run(const Computed *x) { return run_new(x->run->e); }

void computed_run_free(ComputedRun *r) {
    if (!r) return;
    arena_free(&r->keep);
    arena_free(&r->values);
    free(r);
}

static bool any_mark(void *ud, const char *p) {
    (void)ud, (void)p;
    return true;
}

bool computed_value(Computed *x, ComputedRun *r, const Row *row, Value *v) {
    if (!r) r = x->run;
    const size_t marks = json_marks_made();
    arena_release(&r->values, r->start);
    r->ctx.row = row->vals;
    r->ctx.rowid = row->rowid;
    const bool ok = eval_quiet(&r->ctx, r->e, v);
    if (json_marks_made() != marks) json_marks_drop(marks, any_mark, NULL);
    if (!ok || (v->type != VT_NULL && v->type != VT_INT && v->type != VT_REAL)) computed_saw(x, !ok || v->type != VT_TEXT || !text_key(v->u.s, v->n).whole);
    return ok;
}

void computed_saw(Computed *x, bool longer) {
    __atomic_store_n(&x->others, true, __ATOMIC_RELAXED);
    if (longer) __atomic_store_n(&x->longer, true, __ATOMIC_RELAXED);
}

const Expr *computed_expr(const Computed *x) { return x->run->e; }

void computed_free(Computed *x) {
    if (!x) return;
    computed_run_free(x->run);
    free(x);
}

/* ---- the table's copies ---- */

/* Expressions that were worked out without a copy, and for how many rows. */
enum { SEEN = 32 };
typedef struct ComputedSeen {
    uint64_t hash;
    double before, rows; /* until the run of a query that saw it last, and with that one */
    const Db *db;
    uint64_t run;
} ComputedSeen;

static ColCache *copy_of(CacheSet *cs, uint64_t hash, const Expr *e) {
    for (ColCache *c = cs->colcache; c; c = c->next) {
        if (c->of && c->of->hash == hash && same_expr(c->of->run->e, e)) return c;
    }
    return NULL;
}

/* Is it time to have one? It was worked out for the table's rows before; or
 * is about to be (all, or most) and costs something: then the copy is made
 * on all cores, faster than row after row on one. */
static bool wanted(CacheSet *cs, const Table *t, const Db *db, uint64_t hash, size_t rows, bool costly) {
    enum { SHARED = ROWS_FROM(4 * CC_B) };
    if (!cs->computed_seen) cs->computed_seen = xcalloc(SEEN, sizeof *cs->computed_seen);
    ComputedSeen *s = cs->computed_seen;
    int i = 0;
    while (i < SEEN && s[i].hash != hash) i++;
    ComputedSeen now = i < SEEN ? s[i] : (ComputedSeen){.hash = hash};
    if (i == SEEN || now.db != db || now.run != db->runs) { /* (a query may ask in several places) */
        now.before = now.rows;
        now.db = db;
        now.run = db->runs;
    }
    if (now.rows < now.before + (double)rows) now.rows = now.before + (double)rows;
    const bool yes = now.before * (costly ? 8 : 2) >= (double)t->rows.len || /* (made on all cores, without the scan around it) */ (costly && rows * 2 >= t->rows.len && t->rows.len >= SHARED && threads_max() > 1);
    memmove(s + 1, s, sizeof *s * (size_t)(i < SEEN ? i : SEEN - 1)); /* (the latest first) */
    s[0] = now;
    return yes;
}

/* It fails for each of a few rows ('now', malformed JSON): no copy. */
static bool always_fails(Computed *x, const Table *t) {
    enum { TRY = 8 };
    for (size_t i = 0; i < TRY; i++) {
        Value v;
        if (computed_value(x, NULL, t->rows.items[i * t->rows.len / TRY], &v)) return false;
    }
    return true;
}

/* Was x made for the statement that runs? It may want it for its next row. */
static bool of_run(const Computed *x, const Db *db) { return x->db == db && x->run_nr == db->runs; }

static ColCache *copy_new(CacheSet *cs, const Table *t, const Db *db, uint64_t hash, const Expr *e) {
    if (mem_full(t->rows.len * 20)) return NULL;
    Computed *x = xcalloc(1, sizeof *x);
    x->run = run_new(e);
    x->hash = hash;
    if (always_fails(x, t)) {
        computed_free(x);
        return NULL;
    }
    int n = 0;
    ColCache **oldest = NULL;
    for (ColCache **p = &cs->colcache; *p; p = &(*p)->next) {
        if (!(*p)->of) continue;
        n++;
        const Computed *x1 = (*p)->of, *x0 = oldest ? (*oldest)->of : NULL; /* (first those that no other query asked for) */
        if (of_run(x1, db)) continue;
        if (!x0 || (x1->again == x0->again ? x1->used < x0->used : !x1->again)) oldest = p;
    }
    if (n >= MOST_COMPUTED && !oldest) {
        computed_free(x);
        return NULL;
    }
    if (n >= MOST_COMPUTED) { /* (others may be reading it) */
        ColCache *gone = *oldest;
        *oldest = gone->next;
        cache_retire_copy(cs, gone);
    }
    ColCache *c = cc_new(cs, t, COMPUTED + __atomic_fetch_add(&cs->ncomputed, 1, __ATOMIC_RELAXED));
    c->of = x;
    return c;
}

/* ---- expressions on another table's row ---- */

/* Does e read that row alone? (*by: the first lookup found) */
static bool beside(const Expr *e, const Expr **by) {
    if (!e) return true;
    if (e->kind == EX_COLUMN) return false;
    if (e->kind == EX_LOOKUP) {
        const DimRef *d = e->dim;
        if (!d || d->hits || d->of || (d->col >= d->t->ncols && d->t->ipk < 0)) return false;
        if (!*by) *by = e;
        return d->t == (*by)->dim->t && d->by == (*by)->dim->by && same_expr(e->a, (*by)->a);
    }
    if (!beside(e->a, by) || !beside(e->b, by) || !beside(e->c, by)) return false;
    for (int i = 0; i < e->nargs; i++) {
        if (!beside(e->args[i], by)) return false;
    }
    return true;
}

/* The lookups in e, a tree of our own, become that table's columns. */
static void on_that_row(Expr *e) {
    if (!e) return;
    if (e->kind == EX_LOOKUP) {
        const DimRef *d = e->dim;
        e->kind = EX_COLUMN;
        e->col = d->col < d->t->ncols ? d->col : d->t->ipk;
        e->depth = 0;
        e->name = "";
        e->a = NULL;
        e->dim = NULL;
        return;
    }
    on_that_row(e->a);
    on_that_row(e->b);
    on_that_row(e->c);
    for (int i = 0; i < e->nargs; i++) on_that_row(e->args[i]);
}

int computed_beside(const Computed *x, const Expr **by) {
    *by = NULL;
    if (!beside(x->run->e, by) || !*by) return -1;
    Table *t = (*by)->dim->t;
    bool costly = false;
    CacheSet *cs = t->version == (*by)->dim->version && t->rows.len ? cache_use(t) : NULL;
    if (!cs) return -1;
    Arena a;
    arena_init(&a, 4096);
    Expr *e = tree_copy(&a, x->run->e);
    on_that_row(e);
    ColCache *c = NULL;
    if (suits(e, t, &costly)) {
        const uint64_t hash = hash_expr(1, e);
        cache_build_lock(cs);
        c = copy_of(cs, hash, e);
        if (!c) c = copy_new(cs, t, x->db, hash, e);
        if (c) {
            c->of->used = ++cs->computed_uses;
            if (!c->of->db) c->of->db = x->db, c->of->run_nr = x->run_nr;
        }
        cache_build_unlock(cs);
    }
    arena_free(&a);
    return c ? c->col : -1;
}

static bool has_vectors(const Table *t) {
    for (int c = 0; c < t->ncols; c++) {
        if (t->cols[c].vec_dims > 0) return true;
    }
    return false;
}

typedef struct Swap {
    EvalCtx *ctx;
    const Table *t;
    CacheSet *cs;
    size_t rows;
    bool numbers; /* only copies of numbers and NULLs are of use, */
    bool keys;    /* … of texts that their keys tell, too */
} Swap;

/* (else it is as good as none: using it means to work out the values.) */
static bool mostly_read(const ColCache *c) {
    size_t unread = 0;
    const size_t nb = cc_nblocks(c->n);
    for (size_t b = 0; b < nb; b++) unread += __atomic_load_n(&c->bver[b], __ATOMIC_RELAXED) == UINT64_MAX;
    return c->n && unread * 4 <= nb;
}

static bool one_of(const char *name, const char *const *names) {
    while (*names && strcmp(name, *names) != 0) names++;
    return *names;
}

/* Is each value of e a text or NULL (AFF_TEXT), a number or NULL
 * (AFF_NUMERIC)? -1: not known. */
static int always(const Expr *e) {
    static const char *const texts[] = {"upper", "lower", "trim", "ltrim", "rtrim", "replace", "printf", "format", "hex", "date", "time", "datetime", "strftime", NULL};
    static const char *const numbers[] = {"length", "octet_length", "abs", "round", "instr", "unicode", "unixepoch", "julianday", "sign", NULL};
    if (e->kind == EX_FUNC) return !e->fdef || e->win || e->agg ? -1 : one_of(e->fdef->name, texts) ? AFF_TEXT : one_of(e->fdef->name, numbers) ? AFF_NUMERIC : -1;
    if (e->kind == EX_LIKE || e->kind == EX_BETWEEN || e->kind == EX_IN) return AFF_NUMERIC;
    if (e->kind == EX_UNARY) return e->op == OP_NEG || e->op == OP_NOT || e->op == OP_BITNOT ? AFF_NUMERIC : -1;
    if (e->kind != EX_BINARY || e->rown || e->op == OP_PTR || e->op == OP_PTR2) return -1;
    return e->op == OP_CONCAT ? AFF_TEXT : AFF_NUMERIC;
}

/* The column that stands for e's values, or NULL. */
static Expr *column_for(const Swap *s, const Expr *e) {
    bool costly = false;
    if (e->rown > 1 && e->kind != EX_IN && e->kind != EX_ROWCMP) return NULL;
    if (!suits(e, s->t, &costly) || !reads_column(e)) return NULL;
    const uint64_t hash = hash_expr(1, e);
    cache_build_lock(s->cs);
    ColCache *c = copy_of(s->cs, hash, e);
    if (!c || !mostly_read(c)) {
        const bool now = s->rows && (costly || has_vectors(s->t)) && wanted(s->cs, s->t, s->ctx->db, hash, s->rows, costly);
        c = !now ? NULL : c ? c : copy_new(s->cs, s->t, s->ctx->db, hash, e);
    }
    if (c) {
        Computed *x = c->of;
        const Db *db = s->ctx->db;
        x->used = ++s->cs->computed_uses;
        if (!x->db) x->db = db, x->run_nr = db->runs;
        else x->again = x->again || x->db != db || x->run_nr != db->runs;
    }
    if (c && ((s->numbers && __atomic_load_n(&c->of->others, __ATOMIC_RELAXED)) || (s->keys && __atomic_load_n(&c->of->longer, __ATOMIC_RELAXED)))) c = NULL;
    const int col = c ? c->col : -1;
    cache_build_unlock(s->cs);
    if (col < 0) return NULL;
    Expr *o = arena_alloc(s->ctx->arena, sizeof *o);
    *o = (Expr){.kind = EX_COLUMN, .off = e->off, .end = e->end, .name = "", .col = col, .aff = expr_affinity_of(e), .coll = e->coll, .bound = true, .number = always(e) == AFF_NUMERIC};
    return o;
}

static Expr *with(const Swap *s, const Expr *w, Expr *a, Expr *b) {
    if (!a || (w->b && !b)) return NULL;
    Expr *o = arena_alloc(s->ctx->arena, sizeof *o);
    *o = *w;
    o->a = a;
    o->b = b;
    return o;
}

static bool compares(const Expr *w) { return w->kind == EX_BINARY && (w->op == OP_EQ || w->op == OP_NE || w->op == OP_IS || w->op == OP_ISNOT || (w->op >= OP_LT && w->op <= OP_GE)); }

/* An operand of a comparison with something fixed. */
static Expr *operand(const Swap *s, const Expr *e) { return is_copy_column(s->t, e) || expr_fixed(e) ? (Expr *)e : column_for(s, e); }

/* The values of a, which stand for those of w->a in w, IN (SELECT …), as the
 * comparison has them: the subquery's column says TEXT or a number, and all
 * of them are that already. False: they would be compared otherwise. */
static bool as_compared(const Swap *s, const Expr *w, Expr *a) {
    DbError *saved = s->ctx->err, scratch = {0};
    s->ctx->err = &scratch;
    const bool bound = w->sub->ran || check_unrun(s->ctx, (Expr *)w);
    s->ctx->err = saved;
    if (!bound || in_select_coll(w) != a->coll) return false; /* (lower(p) IN (SELECT q …) goes by q's collation, but a column by its own) */
    const int kind = always(w->a), theirs = w->sub->res0 && a->coll == COLL_BINARY ? expr_affinity_of(w->sub->res0) : -1; /* (a column would bring BINARY, an expression has none) */
    if (a->aff < 0 && kind >= 0 && (kind == AFF_TEXT ? theirs == AFF_TEXT : theirs == AFF_INTEGER || theirs == AFF_REAL || theirs == AFF_NUMERIC)) a->aff = kind;
    return true;
}

static Expr *swapped(const Swap *s, const Expr *w) {
    if (w->konst || is_copy_column(s->t, w)) return (Expr *)w;
    if (w->kind == EX_BINARY && (w->op == OP_AND || w->op == OP_OR)) {
        Expr *a = swapped(s, w->a);
        return with(s, w, a, a ? swapped(s, w->b) : NULL);
    }
    if (w->kind == EX_UNARY && w->op == OP_NOT) return with(s, w, swapped(s, w->a), NULL);
    const bool fixed = w->kind == EX_IN || (w->kind == EX_BETWEEN && expr_fixed(w->b) && expr_fixed(w->c)) || (compares(w) && (expr_fixed(w->a) || expr_fixed(w->b)));
    if (fixed && !w->rown && !w->coll) {
        Expr *a = operand(s, w->a);
        if (a && a != w->a && w->kind == EX_IN && w->sub && !as_compared(s, w, a)) return NULL;
        return with(s, w, a, w->b && a && compares(w) ? operand(s, w->b) : w->b);
    }
    return column_for(s, w);
}

static bool may_have(EvalCtx *ctx, const Table *t, size_t rows, Swap *s) {
    enum { FEW = ROWS_FROM(1024) };
    static _Thread_local int on = -1;
    if (on < 0) on = strcmp(default_method("filter_scan"), "columns") == 0;
    if (!on || t->rows.len < FEW || t->gen || t->stream || t->origin || !ctx->db) return false;
    CacheSet *cs = rows ? cache_use(t) : cache_peek(t);
    *s = (Swap){.ctx = ctx, .t = t, .cs = cs, .rows = rows};
    return cs && (rows || __atomic_load_n(&cs->ncomputed, __ATOMIC_RELAXED));
}

Expr *computed_term(EvalCtx *ctx, const Expr *w, const Table *t, size_t rows) {
    Swap s;
    return may_have(ctx, t, rows, &s) ? swapped(&s, w) : NULL;
}

Expr *computed_numbers(EvalCtx *ctx, const Expr *e, const Table *t, size_t rows) {
    Swap s;
    if (!may_have(ctx, t, rows, &s)) return NULL;
    s.numbers = true;
    return column_for(&s, e);
}

int computed_key(EvalCtx *ctx, const Expr *e, const Table *t, size_t rows) {
    Swap s;
    if (expr_collation(e) || !may_have(ctx, t, rows, &s)) return -1;
    s.keys = true;
    const Expr *c = column_for(&s, e);
    return c ? c->col : -1;
}

bool computed_keys_told(const Table *t, int col) {
    if (col < COMPUTED) return true;
    CacheSet *cs = cache_use(t);
    if (!cs) return false;
    cache_build_lock(cs); /* (another session may be putting a copy into the list) */
    const ColCache *c = cc_find(cs, col);
    const bool told = c && !__atomic_load_n(&c->of->longer, __ATOMIC_RELAXED);
    cache_build_unlock(cs);
    return told;
}

bool computed_possible(EvalCtx *ctx, const Expr *e, const Table *t) {
    Swap s;
    bool costly = false;
    if (!may_have(ctx, t, 1, &s) || expr_collation(e) || !suits(e, t, &costly) || !reads_column(e) || !(costly || has_vectors(t))) return false;
    cache_build_lock(s.cs);
    const ColCache *c = copy_of(s.cs, hash_expr(1, e), e);
    const bool ok = !c || !__atomic_load_n(&c->of->longer, __ATOMIC_RELAXED);
    cache_build_unlock(s.cs);
    return ok;
}
