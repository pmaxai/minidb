/* An OR whose sides all find rows by an index or the rowid (SQLite's
 * MULTI-INDEX OR), as one more way to go through a table (joincost.c), and
 * the rows of a small table in the order that gives: those of the first
 * side as a query for that side alone would read them, then those of the
 * next one that are not among them, and so on. */
#include "joincost_int.h"
#include "select_int.h"

#include <string.h>

static bool is(const Expr *e, OpKind op) { return e->kind == EX_BINARY && e->op == op; }

/* What the sides of w, part of p's condition number `of`, cost together, the
 * cheapest way for each; false: one of them has none. The conditions beside
 * the OR find rows for each side, too. */
static bool all_sides(const Plan *p, int s, int of, const Expr *w, int *run, int *out) {
    if (is(w, OP_OR)) return all_sides(p, s, of, w->a, run, out) && all_sides(p, s, of, w->b, run, out);
    Plan *q = arena_alloc(p->sc->ctx->arena, sizeof *q);
    q->sc = p->sc;
    q->n = p->n;
    memcpy(q->rows, p->rows, sizeof q->rows);
    q->side = true;
    q->side_run = -1;
    jc_add_terms(q, w, 0, false);
    jc_more_terms(q);
    for (int i = 0; i < p->nt && q->nt < TERMS; i++) {
        if (i == of) continue;
        q->t[q->nt] = p->t[i];
        q->t[q->nt++].derived = true;
    }
    jc_source_loops(q, s);
    if (q->side_run < 0) return false;
    *run = *run < 0 ? q->side_run : jc_sum(*run, q->side_run);
    *out = *out < 0 ? q->side_out : jc_sum(*out, q->side_out);
    return true;
}

void jc_side_loops(Plan *p, int s) {
    const Table *t = p->sc->sl->src[s].t;
    if (p->n > 1 || p->raw || t->fts || t->auto_index || t->rows.len > 4096) return; /* (larger ones come in whatever order is fast) */
    for (int i = 0; i < p->nt; i++) {
        const Term *x = &p->t[i];
        int run = -1, out = -1;
        if (x->derived || x->outer || !is(x->w, OP_OR) || !all_sides(p, s, i, x->w, &run, &out)) continue;
        jc_add_loop(p, (Loop){.src = s, .terms = 1ull << i, .run = run + 1, .out = out, .order = BY_SIDES, .sides = x->w});
    }
}

/* ---- the rows ---- */

typedef struct Sides {
    Scan *sc;
    const Select *s;
    const Expr *rest; /* WHERE's other terms (NULL: none) */
    bool *seen;       /* per row of the table */
    uint32_t *pos;
    size_t n;
    int nshown;
    StrBuf how;       /* EXPLAIN: what finds the first of them */
} Sides;

enum { SHOWN = 4 };

static Expr *both(Arena *a, const Expr *l, const Expr *r) {
    if (!l || !r) return (Expr *)(l ? l : r);
    Expr *e = arena_alloc(a, sizeof *e);
    *e = (Expr){.kind = EX_BINARY, .op = OP_AND, .a = (Expr *)l, .b = (Expr *)r, .off = l->off, .end = r->end};
    return e;
}

static const Expr *without(Arena *a, const Expr *w, const Expr *sides) {
    if (w == sides || w->factored) return NULL;
    if (!is(w, OP_AND)) return w;
    return both(a, without(a, w->a, sides), without(a, w->b, sides));
}

static bool add_side(Sides *d, const Expr *w) {
    if (is(w, OP_OR)) return add_side(d, w->a) && add_side(d, w->b);
    Arena *a = d->sc->ctx->arena;
    EvalCtx ctx = *d->sc->ctx;
    DbError scratch = {0};
    Select *q = arena_alloc(a, sizeof *q);
    *q = *d->s;
    q->where = both(a, w, d->rest);
    q->order = NULL;
    q->group = NULL;
    q->having = q->limit = q->offset = NULL;
    q->norder = q->ngroup = 0;
    q->distinct = q->correlated = false;
    q->plan = NULL;
    q->order_ref = NULL;
    ctx.sel = q;
    ctx.err = &scratch;
    Db *db = ctx.db;
    __typeof__(db->plan) plan = db->plan;
    __typeof__(*db->plan) lines = {0}; /* (EXPLAIN has a line for all of it) */
    if (plan) db->plan = &lines;
    Scan one;
    scan_init(&one, d->sc->sl, d->sc->items, &ctx);
    scan_narrow(&one, q->where);
    scan_covering(&one, q);
    db->plan = plan;
    const char *by = lines.len ? strstr(lines.items[0], " USING ") : NULL;
    if (plan && ++d->nshown <= SHOWN) sb_printf(&d->how, "%s%s", d->nshown > 1 ? ", " : "", by ? by + strlen(" USING ") : "SCAN");
    vec_free(&lines);
    bool ok = !one.failed;
    while (ok && scan_next(&one, &ok)) {
        bool keep = true;
        if (!one.exact) ok = where_ok(&ctx, q->where, &keep);
        if (!ok || !keep || d->seen[one.cur]) continue;
        d->seen[one.cur] = true;
        d->pos[d->n++] = (uint32_t)one.cur;
    }
    return ok;
}

bool scan_by_sides(Scan *sc, const Select *s, const Expr *sides) {
    Arena *a = sc->ctx->arena;
    const size_t n = sc->sl->src[0].t->rows.len;
    Sides d = {.sc = sc, .s = s, .rest = without(a, s->where, sides), .seen = arena_alloc(a, n + 1), .pos = arena_alloc_raw(a, sizeof *d.pos * (n + 1))};
    Db *db = sc->ctx->db;
    const bool ok = add_side(&d, sides);
    if (ok && db->plan) {
        if (sc->note_at < db->plan->len) {
            db->plan->len--;
            memmove(db->plan->items + sc->note_at, db->plan->items + sc->note_at + 1, sizeof *db->plan->items * (db->plan->len - sc->note_at));
        }
        plan_note(db, "SEARCH %s USING MULTI-INDEX OR (%s%s)", sc->sl->src[0].name, sb_cstr(&d.how), d.nshown > SHOWN ? ", …" : "");
        sc->note_at = SIZE_MAX;
    }
    sb_free(&d.how);
    if (!ok) return false; /* (whoever tests WHERE reports the error) */
    sc->ix = d.pos;
    sc->ix_n = d.n;
    sc->ix_key = NULL;
    sc->ix_neq = 0;
    sc->xp = NULL;
    sc->next = 0;
    sc->narrowed = sc->exact = true;
    return true;
}
