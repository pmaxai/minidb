/* Rows for `a = 1 OR b = 2`: each side by an index of its own (SQLite's
 * MULTI-INDEX OR), and for lists of row values, `(a, b) IN ((1, 2), …)`,
 * which are an OR of `a = 1 AND b = 2` and so on (ixpick.c). */
#include "ixpick_int.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { SIDES = 256, SHOWN = 4 };

typedef struct Sides {
    const Expr *w[SIDES];
    int n;
} Sides;

/* The sides of an OR; false: too many. */
static bool or_sides(const Expr *e, Sides *s) {
    if (e->kind == EX_BINARY && e->op == OP_OR) return or_sides(e->a, s) && or_sides(e->b, s);
    if (s->n == SIDES) return false;
    s->w[s->n++] = e;
    return true;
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
    if (w->kind != EX_IN || !w->rown || w->negated || w->sub || w->a->kind != EX_ROW || w->nargs < 1) return false;
    for (int i = 0; i < w->nargs; i++) {
        const Expr *r = w->args[i];
        if (r->kind != EX_ROW || r->nargs != w->rown || s->n == SIDES) return false;
        Expr *all = NULL;
        for (int j = 0; j < w->rown; j++) {
            if (!r->args[j]->konst || expr_affinity_of(r->args[j]) != -1) return false;
            Expr *eq = binary(a, OP_EQ, w->a->args[j], r->args[j]);
            all = all ? binary(a, OP_AND, all, eq) : eq;
        }
        s->w[s->n++] = all;
    }
    return true;
}

static int cmp_pos(const void *a, const void *b) {
    const uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return (x > y) - (x < y);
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
    if (r->n) qsort(r->pos, r->n, sizeof *r->pos, cmp_pos);
    for (size_t k = 0; k < r->n; k++) {
        if (!n || r->pos[k] != r->pos[n - 1]) r->pos[n++] = r->pos[k];
    }
    return n;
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

bool ix_find_or(Scan *sc, Table *t, const Terms *ts, size_t most, Found *f, const char **how) {
    EvalCtx *ctx = sc->ctx;
    int nxp = -1;
    const XPath *xp = NULL;
    for (int i = 0; i < ts->n; i++) {
        const Expr *w = ts->t[i].w;
        const bool list = w->kind == EX_IN && w->rown;
        if (!list && !(w->kind == EX_BINARY && w->op == OP_OR)) continue;
        Sides *s = arena_alloc_raw(ctx->arena, sizeof *s);
        s->n = 0;
        if (!(list ? row_sides(ctx->arena, w, s) : or_sides(w, s))) continue;
        if (nxp < 0) xp = xpaths_of(ctx->db, t, &nxp);
        const Db *db = ctx->db;
        StrBuf text = {0};
        Rows r = {0};
        bool ok = true;
        for (int k = 0; k < (list ? 1 : s->n) && ok; k++) ok = find_side(sc, t, s->w[k], ts, i, xp, nxp, NULL, NULL);
        for (int k = 0; k < s->n && ok; k++) {
            Found g;
            ok = find_side(sc, t, s->w[k], ts, i, xp, nxp, &g, db && db->plan && k < SHOWN ? &text : NULL) && r.n + g.n <= most;
            if (ok) add_rows(ctx->arena, &r, &g);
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
