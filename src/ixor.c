/* Rows for `a = 1 OR b = 2`: each side by an index of its own (SQLite's
 * MULTI-INDEX OR), and for lists of row values, `(a, b) IN ((1, 2), …)`,
 * which are an OR of `a = 1 AND b = 2` and so on (ixpick.c). */
#include "ixpick_int.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { SIDES = 1 << 20, SHOWN = 4, LISTED = 16 };

typedef struct Sides {
    Arena *a;
    const Expr **w;
    int n, cap;
} Sides;

static bool add_side(Sides *s, const Expr *e) {
    if (s->n == SIDES) return false;
    if (s->n == s->cap) {
        const int cap = s->cap ? s->cap * 4 : 16;
        s->w = arena_realloc(s->a, s->w, sizeof *s->w * (size_t)s->cap, sizeof *s->w * (size_t)cap);
        s->cap = cap;
    }
    s->w[s->n++] = e;
    return true;
}

/* The sides of an OR; false: too many. */
static bool or_sides(const Expr *e, Sides *s) {
    if (e->kind == EX_BINARY && e->op == OP_OR) return or_sides(e->a, s) && or_sides(e->b, s);
    return add_side(s, e);
}

static Expr *binary(Arena *a, OpKind op, Expr *l, Expr *r) {
    Expr *e = arena_alloc(a, sizeof *e);
    e->kind = EX_BINARY;
    e->op = op;
    e->a = l;
    e->b = r;
    e->off = l->off;
    if (op == OP_EQ) e->coll = compare_collation(l, r);
    return e;
}

/* The rows of w, `(a, b) IN ((1, 2), …)`, as conditions; false if it is
 * something else. (Values without an affinity of their own compare as with
 * the =.) */
static bool row_sides(Arena *a, const Expr *w, Sides *s) {
    if (w->kind != EX_IN || !w->rown || w->negated || w->a->kind != EX_ROW) return false;
    const Select *q = w->sub; /* (IN (VALUES (1, 2), …) is a query, which is not bound yet: literals only) */
    if (q ? !q->values || q->compound || q->next || q->norder || q->limit || q->values_len != w->rown : w->nargs < 1) return false;
    for (int i = 0; i < (q ? q->nvalues : w->nargs); i++) {
        const Expr *r = q ? NULL : w->args[i];
        if (r && (r->kind != EX_ROW || r->nargs != w->rown)) return false;
        Expr *all = NULL;
        for (int j = 0; j < w->rown; j++) {
            Expr *x = r ? r->args[j] : q->values[i][j];
            if (r ? !x->konst || expr_affinity_of(x) != -1 : x->kind != EX_LITERAL) return false;
            Expr *eq = binary(a, OP_EQ, w->a->args[j], x);
            all = all ? binary(a, OP_AND, all, eq) : eq;
        }
        if (!add_side(s, all)) return false;
    }
    return true;
}

typedef struct {
    uint32_t *pos;
    size_t n, cap;
} Rows;

static void add_rows(Arena *a, Rows *r, const Found *f) {
    if (r->n + f->n > r->cap) {
        const size_t cap = (r->n + f->n) * 2 + 16;
        r->pos = arena_realloc(a, r->pos, r->cap * sizeof *r->pos, cap * sizeof *r->pos);
        r->cap = cap;
    }
    for (size_t i = 0; i < f->n; i++) r->pos[r->n++] = f->pos ? f->pos[i] : (uint32_t)(f->from + i);
}

/* r's rows in ascending order, each once: how many. */
static size_t ascending(Arena *a, Rows *r, size_t rows) {
    size_t n = 0;
    if (r->n * 16 > rows) { /* (many: marked) */
        bool *set = arena_alloc(a, rows + 1);
        for (size_t k = 0; k < r->n; k++) set[r->pos[k]] = true;
        for (size_t i = 0; i < rows; i++) {
            if (set[i]) r->pos[n++] = (uint32_t)i;
        }
        return n;
    }
    u32_sort(r->pos, r->n);
    for (size_t k = 0; k < r->n; k++) {
        if (!n || r->pos[k] != r->pos[n - 1]) r->pos[n++] = r->pos[k];
    }
    return n;
}

/* Leaves out the rows from r->pos[was] on that side w itself does not let
 * through; false: a condition fails (whoever tests WHERE reports it). */
static bool passing(EvalCtx *ctx, const Table *t, const Expr *w, Rows *r, size_t was) {
    EvalCtx in = *ctx;
    DbError scratch = {0};
    in.err = &scratch;
    size_t n = was;
    for (size_t i = was; i < r->n; i++) {
        const Row *row = t->rows.items[r->pos[i]];
        Value v;
        in.row = row->vals;
        in.rowid = row->rowid;
        if (!eval_expr(&in, w, &v)) return false;
        if (value_truth(v) == 1) r->pos[n++] = r->pos[i];
    }
    r->n = n;
    return true;
}

/* The rows that side w (with the other terms of WHERE) lets through, by the
 * index that promises the fewest; false if none can be used now. f NULL:
 * is there one at all? */
static bool find_side(Scan *sc, Table *t, const Expr *w, const Terms *ts, int but, const XPath *xp, int nxp, Found *f, StrBuf *how) {
    const Expr *all[AND_TERMS];
    int n = narrow_terms(w, all, 0);
    const int own = n;
    for (int i = 0; i < ts->n && n < AND_TERMS; i++) {
        if (i != but) all[n++] = ts->t[i].w;
    }
    Terms side;
    ix_terms_of(sc->ctx->arena, all, n, t, nxp > 0, &side);
    Pick p[PICKS];
    const int np = ix_picks(t, xp, nxp, &side, p);
    uint32_t tried = 0;
    for (int round = 0; round < np; round++) {
        int at = -1;
        for (int i = 0; i < np; i++) {
            if (!(tried >> i & 1) && (at < 0 || p[i].est < p[at].est)) at = i;
        }
        tried |= 1u << at;
        if (!(p[at].on_items & ((1u << own) - 1))) continue; /* (it has to narrow this side) */
        if (f && !ix_find(sc, t, &side, &p[at], f)) return false; /* (not yet: a scan for all of the OR) */
        if (how) {
            char name[160];
            ix_name(t, &p[at].ix, name, sizeof name);
            sb_printf(how, "%s%s%s", how->len ? ", " : "", name, ix_conditions(t, &side, &p[at], sc->ctx->arena));
        }
        return true;
    }
    return false;
}

/* 5 IN (a, b), a and b columns of the table: a = 5 OR b = 5. */
static bool list_sides(Arena *a, const Expr *w, Sides *s) {
    if (w->kind != EX_IN || w->rown || w->negated || w->sub || !narrow_fixed(w->a) || w->nargs > LISTED) return false;
    const Expr *at[LISTED];
    const int n = or_sides_of(a, w, at, 0, LISTED);
    for (int i = 0; i < n; i++) {
        if (!add_side(s, at[i])) return false;
    }
    return n > 0;
}

bool ix_find_or(Scan *sc, Table *t, const Terms *ts, size_t most, Found *f, const char **how, bool *tested) {
    EvalCtx *ctx = sc->ctx;
    int nxp = -1;
    const XPath *xp = NULL;
    for (int i = 0; i < ts->n; i++) {
        const Expr *w = ts->t[i].w;
        const bool list = w->kind == EX_IN && w->rown;
        if (w->kind != EX_IN && !(w->kind == EX_BINARY && w->op == OP_OR)) continue;
        Sides sides = {.a = ctx->arena}, *s = &sides;
        if (!(list ? row_sides(ctx->arena, w, s) : w->kind == EX_IN ? list_sides(ctx->arena, w, s) : or_sides(w, s))) continue;
        if (nxp < 0) xp = xpaths_of(ctx->db, t, &nxp);
        const Db *db = ctx->db;
        StrBuf text = {0};
        Rows r = {0};
        bool ok = true;
        for (int k = 0; k < (list ? 1 : s->n) && ok; k++) ok = find_side(sc, t, s->w[k], ts, i, xp, nxp, NULL, NULL);
        size_t found = 0;
        *tested = !list && ts->n == 1; /* (then WHERE holds for each row found; a scan would test all sides for each row) */
        const size_t so_many = *tested && s->n > 4 ? most * (size_t)s->n / 4 : most;
        for (int k = 0; k < s->n && ok; k++) {
            Found g;
            const size_t was = r.n;
            ok = find_side(sc, t, s->w[k], ts, i, xp, nxp, &g, db && db->plan && k < SHOWN ? &text : NULL) && (found += g.n) <= so_many;
            if (ok) add_rows(ctx->arena, &r, &g);
            if (ok && *tested) ok = passing(ctx, t, s->w[k], &r, was);
        }
        const char *line = ok ? arena_strndup(ctx->arena, sb_cstr(&text), text.len) : "";
        sb_free(&text);
        if (!ok) continue;
        const size_t n = ascending(ctx->arena, &r, t->rows.len);
        static const uint32_t none = 0;
        *f = (Found){.pos = r.n ? r.pos : &none, .n = n};
        StrBuf all = {0};
        sb_printf(&all, "MULTI-INDEX OR (%s%s)", line, s->n > SHOWN ? ", …" : "");
        *how = arena_strndup(ctx->arena, sb_cstr(&all), all.len);
        sb_free(&all);
        return true;
    }
    return false;
}
