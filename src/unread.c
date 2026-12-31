#include "unread.h"
#include "astwalk.h"
#include "fold_int.h"
#include "itemcols.h"

#include <string.h>

typedef struct Reads {
    const FromItem *it;
    int at;                  /* its place in FROM */
    const char *const *names;
    bool *read;              /* per column */
    int n;
    bool all;
    bool rowid;              /* something is called like a rowid */
} Reads;

static bool same(const char *a, const char *b) { return ascii_casecmp_n(a, strlen(a), b, strlen(b)) == 0; }

/* Without the :1 that a second column of a name gets. */
static size_t base_len(const char *name) {
    const char *colon = strrchr(name, ':');
    return colon ? (size_t)(colon - name) : strlen(name);
}

/* Something is called so: the column may be meant. */
static void name(Reads *r, const char *is) {
    if (!is) return;
    const size_t n = base_len(is);
    r->rowid = r->rowid || is_rowid_name(is);
    for (int i = 0; i < r->n; i++) {
        if (ascii_casecmp_n(r->names[i], base_len(r->names[i]), is, n) == 0) r->read[i] = true;
    }
}

static void in_select(Reads *r, const Select *s);

static void in_order(Reads *r, const OrderTerm *o, int n);

static void in_expr(Reads *r, const Expr *e) {
    if (!e || r->all) return;
    if (e->kind == EX_STAR) r->all = true;
    if (e->kind == EX_COLUMN) {
        name(r, e->name);
        if (e->star > 0 && e->star_src == r->at && e->star <= r->n) r->read[e->star - 1] = true;
        if (!e->name) r->all = true;
    }
    in_expr(r, e->a);
    in_expr(r, e->b);
    in_expr(r, e->c);
    for (int i = 0; i < e->nargs; i++) in_expr(r, e->args[i]);
    in_order(r, e->agg_order, e->nagg_order);
    if (e->sub) in_select(r, e->sub);
    if (e->win) {
        for (int i = 0; i < e->win->npart; i++) in_expr(r, e->win->part[i]);
        in_order(r, e->win->order, e->win->norder);
        in_expr(r, e->win->fstart_n);
        in_expr(r, e->win->fend_n);
    }
}

static void in_order(Reads *r, const OrderTerm *o, int n) {
    for (int i = 0; i < n; i++) in_expr(r, o[i].e);
}

/* All of s but its results. */
static void in_rest(Reads *r, const Select *s) {
    for (int i = 0; i < s->nctes; i++) in_select(r, s->ctes[i].sel);
    for (int k = 0; k < s->nfrom && !r->all; k++) {
        const FromItem *it = &s->from[k];
        if (it->sub && it != r->it) in_select(r, it->sub);
        for (int i = 0; i < it->nargs; i++) in_expr(r, it->args[i]);
        in_expr(r, it->on);
        for (int i = 0; i < it->nusing; i++) name(r, it->using_cols[i]);
        for (int i = 0; it->flat && i < it->flat->ncols; i++) in_expr(r, it->flat->cols[i]);
        if (it->natural) r->all = true;
    }
    in_expr(r, s->where);
    in_expr(r, s->where_was);
    in_expr(r, s->having);
    in_expr(r, s->limit);
    in_expr(r, s->offset);
    for (int i = 0; i < s->ngroup; i++) in_expr(r, s->group[i]);
    in_order(r, s->order, s->norder);
    for (int i = 0; i < s->nwin; i++) {
        for (int j = 0; j < s->win_specs[i]->npart; j++) in_expr(r, s->win_specs[i]->part[j]);
        in_order(r, s->win_specs[i]->order, s->win_specs[i]->norder);
    }
}

/* A query inside the reading one: what it names may be the item's, whatever
 * tables of its own it has. */
static void in_select(Reads *r, const Select *s) {
    for (; s && !r->all; s = s->next) {
        if (s->compound) in_select(r, s->compound);
        for (int i = 0; i < s->ncols; i++) {
            if (s->cols[i].e->kind != EX_STAR) in_expr(r, s->cols[i].e); /* (a * is of its own tables) */
        }
        for (int v = 0; v < s->nvalues; v++) {
            for (int c = 0; c < s->values_len; c++) in_expr(r, s->values[v][c]);
        }
        in_rest(r, s);
    }
}

/* The results of the reading query itself, of which it may be that nobody
 * reads them either. */
static void in_results(const EvalCtx *ctx, Reads *r, size_t sees) {
    const Select *s = ctx->sel;
    bool star = false;
    for (int i = 0; i < s->ncols; i++) star = star || s->cols[i].e->kind == EX_STAR;
    if (star && s->unread) {
        ItemCols own;
        query_cols(ctx->db, ctx->arena, s, sees, &own);
        if (own.more || own.n != s->nunread) r->all = true;
        for (int i = 0; i < own.n && !r->all; i++) {
            if (!s->unread[i]) name(r, own.names[i]);
        }
    }
    for (int i = 0; i < s->ncols; i++) {
        const Expr *e = s->cols[i].e;
        if (e->kind == EX_STAR && !s->unread) r->all = r->all || !e->table || same(item_called(r->it), e->table);
        else if (e->kind != EX_STAR && (star || !s->unread || !s->unread[i])) in_expr(r, e);
    }
}

bool select_needs_all(const Select *s) {
    for (const Select *c = s->compound; c; c = c->next) {
        if ((c->next && c->next_op != CO_UNION_ALL) || select_needs_all(c)) return true;
    }
    if (s->compound || s->values) return false;
    bool all = s->distinct || s->ngroup || s->having;
    for (int i = 0; i < s->ncols && !all; i++) all = agg_find(s->cols[i].e) || has_window(s->cols[i].e);
    return all;
}

void unread_note(const EvalCtx *ctx, const FromItem *it, Select *sub, const char *const *names, int nnames, size_t sees) {
    const Select *s = ctx->sel;
    Db *db = ctx->db;
    if (!s || !sub || sub->ran || sub->nested || sub->unread || s->nested || s->compound || s->values || it < s->from || it >= s->from + s->nfrom) return;
    bool some = sub->limit && !sub->compound; /* (a column's value costs nothing; but which rows are the first ones may be a matter of it) */
    for (const Select *c = sub->compound ? sub->compound : sub; c && !some; c = c->next) {
        for (int i = 0; i < c->ncols && !some; i++) some = c->cols[i].e->kind != EX_COLUMN && c->cols[i].e->kind != EX_LITERAL;
    }
    if (!some || select_needs_all(sub)) return;
    ItemCols shown;
    query_cols(db, ctx->arena, sub, sees, &shown);
    if (shown.more || !shown.n || (names && nnames && nnames != shown.n)) return;
    Reads r = {.it = it, .at = (int)(it - s->from), .names = names && nnames ? names : shown.names, .n = shown.n};
    r.read = arena_alloc(ctx->arena, sizeof *r.read * (size_t)r.n);
    in_rest(&r, s);
    for (int i = 0; sub->compound && i < sub->norder; i++) { /* (a plain one's: unread_drop) */
        const Expr *e = sub->order[i].e->kind == EX_COLLATE ? sub->order[i].e->a : sub->order[i].e;
        int64_t at;
        if (term_number(e, &at)) r.read[at >= 1 && at <= r.n ? at - 1 : 0] = true;
        else if (e->kind == EX_COLUMN && !e->table) name(&r, e->name);
        else r.all = true;
    }
    in_results(ctx, &r, db->ctes.len);
    if (r.all) return;
    bool *unread = arena_alloc(ctx->arena, sizeof *unread * (size_t)r.n);
    for (int i = 0; i < r.n; i++) unread[i] = !r.read[i];
    for (Select *c = sub->compound ? sub->compound : sub; c; c = sub->compound ? c->next : NULL) {
        c->unread = unread;
        c->nunread = r.n;
    }
    if (sub->compound) sub->unread = unread, sub->nunread = r.n;
}

bool unread_all(const EvalCtx *ctx, const FromItem *it, const Select *sub, const char *const *names, int nnames, size_t sees) {
    const Select *s = ctx->sel;
    if (!s || !sub || sub->nested || s->nested || s->compound || s->values || it < s->from || it >= s->from + s->nfrom) return false;
    ItemCols shown;
    query_cols(ctx->db, ctx->arena, sub, sees, &shown);
    if (shown.more || !shown.n || (names && nnames && nnames != shown.n)) return false;
    Reads r = {.it = it, .at = (int)(it - s->from), .names = names && nnames ? names : shown.names, .n = shown.n};
    r.read = arena_alloc(ctx->arena, sizeof *r.read * (size_t)r.n);
    in_rest(&r, s);
    in_results(ctx, &r, ((Db *)ctx->db)->ctes.len);
    for (int i = 0; i < r.n && !r.all; i++) r.all = r.read[i];
    return !r.all && !r.rowid;
}

typedef struct Asked {
    int col;
    bool found;
} Asked;

static bool names_it(void *ud, Expr **at) {
    Asked *n = ud;
    const Expr *e = *at;
    n->found = n->found || e->sub || (e->kind == EX_COLUMN && !e->depth && e->col == n->col);
    return !n->found && fold_below(*at, names_it, ud);
}

/* A column of a view that nobody reads is no column of the table that is read
 * for it: SQLite folds the view after it has left out the results. (Which
 * index has all that is read, and so which rows LIMIT gives.) */
static void not_used(const Select *s, const ReadySelect *r, const Expr *x) {
    const SourceList *sl = r->sl;
    int k = sl->n - 1;
    while (k > 0 && sl->src[k].base > x->col) k--;
    const Source *src = &sl->src[k];
    const int c = sl->n > 1 ? x->col - src->base : x->col;
    if (c < 0 || c >= src->t->ncols || !src->used) return;
    Asked n = {.col = x->col};
    Select rest = *s;
    rest.ncols = 0;
    fold_each(&rest, false, names_it, &n);
    for (int i = 0; i < r->ncols && !n.found; i++) names_it(&n, &r->rcs[i].e);
    if (!n.found) src->used[c] = false;
}

bool unread_drop(const Select *s, EvalCtx *ctx, ReadySelect *r) {
    if (s->distinct || r->wins.len || r->grouped || r->ncols != s->nunread) return true;
    Expr *null = arena_alloc(ctx->arena, sizeof *null);
    *null = (Expr){.kind = EX_LITERAL, .lit = v_null(), .konst = true};
#ifdef FROM_FEW_ROWS
    null->lit = v_text("(unread)", 8); /* (tools/few_rows.sh: whoever reads it all the same shows) */
#endif
    bool ok = true;
    for (int i = 0; i < r->ncols && ok; i++) {
        bool sorts = !s->unread[i];
        for (int j = 0; r->ref && j < s->norder && !sorts; j++) sorts = r->ref[j] == i;
        const Expr *x = r->rcs[i].e;
        if (sorts || (x->kind == EX_COLUMN && (!x->as || x->depth || !s->limit))) continue;
        if (expr_has_subquery(r->rcs[i].e)) ok = check_unrun(ctx, r->rcs[i].e); /* (is there what it names?) */
        r->rcs[i].e = null;
        if (x->kind == EX_COLUMN) not_used(s, r, x);
    }
    return ok;
}
