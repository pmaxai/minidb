#include "prep.h"

#include "arena.h"
#include "parser.h"

#include <stdlib.h>
#include <string.h>

enum { PREP_MAX_TEXT = 100000 };

struct Prep {
    Arena a;       /* the tree */
    void *image;   /* what it held after parsing */
    Stmt *st;
    ParamSites sites;
};

typedef struct Marks {
    const ParamSites *s;
    size_t found, known;
} Marks;

static void count_mark(void *ud, void *word) {
    Marks *m = ud;
    int64_t w;
    memcpy(&w, word, 8);
    if (w <= PARAM_MARK || w > PARAM_MARK + 32766) return;
    m->found++;
    for (size_t i = 0; i < m->s->v.len; i++) m->known += (void *)&m->s->v.items[i].e->lit.u.i == word;
}

Prep *prep_new(const char *sql, size_t len) {
    if (len > PREP_MAX_TEXT) return NULL;
    Prep *p = xcalloc(1, sizeof *p);
    arena_init(&p->a, 8 * 1024);
    p->a.clean = true;
    Params mark = {.sites = &p->sites};
    DbError err = {0};
    p->st = parse_statement_params(&p->a, sql, len, &mark, &err);
    /* every value the parser put anywhere is one of the known sites (it
     * did not copy or compute with one) */
    Marks m = {.s = &p->sites};
    if (p->st && p->sites.v.len <= 1000) arena_words(&p->a, count_mark, &m);
    if (!p->st || m.found != p->sites.v.len || m.known != p->sites.v.len) {
        prep_free(p);
        return NULL;
    }
    size_t n;
    p->image = arena_save(&p->a, &n);
    return p;
}

static const Value *named_value(const Params *pv, const ParamSite *s) {
    for (int pass = 0; pass < 2; pass++) { /* "name", then ":name" (as parse_param) */
        const char *nm = pass ? s->name : s->name + 1;
        uint32_t nn = pass ? s->n : s->n - 1;
        for (int i = 0; i < pv->n; i++) {
            if (pv->name_lens[i] == nn && memcmp(pv->names[i], nm, nn) == 0) return &pv->vals[i];
        }
    }
    return NULL;
}

static bool set_values(Prep *p, const Params *params) {
    size_t n = p->sites.v.len;
    if (n && !params) return false;
    if (params && (params->all_null || params->sites)) return false;
    if (params && !params->names && params->n != p->st->nparams) return false;
    for (size_t i = 0; i < n; i++) {
        const ParamSite *s = &p->sites.v.items[i];
        const Value *v = !params->names ? (s->idx <= params->n ? &params->vals[s->idx - 1] : NULL)
                         : s->name[0] != '?' ? named_value(params, s)
                                             : NULL;
        if (!v) return false;
        s->e->lit = *v;
    }
    return true;
}

Stmt *prep_bind(Prep *p, const Params *params) {
    arena_restore(&p->a, p->image);
    return set_values(p, params) ? p->st : NULL;
}

/* A copy of an expression as parsed (not bound yet), of the kinds usual in
 * VALUES and SET; false for others (a subquery's tree is not copied). */
static bool copy_expr(Arena *a, const Expr *e, Expr **out) {
    *out = NULL;
    if (!e) return true;
    if (e->kind != EX_LITERAL && e->kind != EX_COLUMN && e->kind != EX_FUNC && e->kind != EX_BINARY && e->kind != EX_UNARY &&
        e->kind != EX_CAST) {
        return false;
    }
    if (e->sub || e->win || e->nagg_order || e->in || e->cache) return false;
    Expr *c = arena_alloc_raw(a, sizeof *c);
    *c = *e;
    if (e->nargs) {
        c->args = arena_alloc_raw(a, sizeof(Expr *) * (size_t)e->nargs);
        for (int i = 0; i < e->nargs; i++) {
            if (!copy_expr(a, e->args[i], &c->args[i])) return false;
        }
    }
    *out = c;
    return copy_expr(a, e->a, &c->a) && copy_expr(a, e->b, &c->b) && copy_expr(a, e->c, &c->c);
}

Stmt *prep_bind_rows(Prep *p, const Params *sets, int n, Arena *a) {
    arena_restore(&p->a, p->image);
    Stmt *st = p->st;
    Insert *ins = st->insert;
    if (st->kind != ST_INSERT || st->explain || st->nctes || st->nret || ins->select || ins->nrows != 1 || ins->nups ||
        !ins->rows || (ins->lits && ins->lits[0]) || ins->conflict == OC_ROLLBACK || ins->conflict == OC_FAIL) {
        return NULL;
    }
    int m = ins->row_len;
    bool plain = true;
    for (int c = 0; c < m; c++) plain = plain && ins->rows[0][c]->kind == EX_LITERAL;
    Expr ***rows = arena_alloc(a, sizeof(Expr **) * ((size_t)n + 1));
    Value **lits = arena_alloc(a, sizeof(Value *) * ((size_t)n + 1));
    for (int i = 0; i < n; i++) {
        if (!set_values(p, &sets[i])) return NULL;
        if (plain) {
            lits[i] = arena_alloc_raw(a, sizeof(Value) * ((size_t)m + 1));
            for (int c = 0; c < m; c++) lits[i][c] = ins->rows[0][c]->lit;
        } else {
            rows[i] = arena_alloc_raw(a, sizeof(Expr *) * ((size_t)m + 1));
            for (int c = 0; c < m; c++) {
                if (!copy_expr(a, ins->rows[0][c], &rows[i][c])) return NULL;
            }
        }
    }
    ins->rows = rows;
    ins->lits = lits;
    ins->nrows = n;
    ins->batch = true;
    return st;
}

void prep_free(Prep *p) {
    if (!p) return;
    arena_free(&p->a);
    free(p->image);
    vec_free(&p->sites.v);
    free(p);
}
