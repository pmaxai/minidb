/* From a parsed query to one that can run (ReadySelect): * written out,
 * names bound, the kind of query it is. Its first run does this; those
 * after it find it done (select.c run_again). */
#include "fold_int.h"
#include "functions.h"
#include "astwalk.h"
#include "select_int.h"

#include <string.h>

static const char *result_name(const ResultCol *rc) {
    if (rc->alias) return rc->alias;
    if (rc->e->as) return rc->e->as; /* (a folded subquery's column) */
    if (rc->e->kind == EX_COLUMN) return rc->e->name; /* binding set the table's spelling */
    if (rc->e->kind == EX_FTS_AUX && rc->e->fts_fn == FTS_FN_RANK) return "rank"; /* hidden column */
    return rc->text;
}

bool term_number(const Expr *e, int64_t *n) {
    if (e->kind == EX_UNARY && (e->op == OP_POS || e->op == OP_NEG) && e->a && term_number(e->a, n)) {
        if (e->op == OP_NEG) *n = -*n;
        return true;
    }
    if (e->kind != EX_LITERAL || e->lit.type != VT_INT || e->truefalse || e->bound) return false;
    if (e->lit.u.i < INT32_MIN || e->lit.u.i > INT32_MAX) return false;
    *n = e->lit.u.i;
    return true;
}

/* May it be worked out twice in a row? */
static bool once_more(const Expr *e) {
    if (!e) return true;
    if (e->sub || (e->kind == EX_FUNC && (!e->fdef || e->fdef->nondet || strcmp(e->fdef->name, "embed") == 0))) return false;
    for (int i = 0; i < e->nargs; i++) {
        if (!once_more(e->args[i])) return false;
    }
    return once_more(e->a) && once_more(e->b) && once_more(e->c);
}

/* ORDER BY 2 COLLATE NOCASE, or name COLLATE NOCASE: *core, the number or the
 * name, becomes result x itself (which way to the rows' order there is depends
 * on the collation; ready_kind's callers look at a result as it is). */
static bool under_collation(Expr *core, const Expr *x, const EvalCtx *ctx) {
    Expr *own = once_more(x) ? bind_result_again(x, ctx) : NULL;
    if (!own) return false;
    *core = *own;
    fold_no_number(core);
    return true;
}

/* ORDER BY terms that are a column number or a result alias refer to a
 * result column (index >= 0); others are evaluated on the source row. */
static bool resolve_order(const Select *s, const BindScope *base, const ResultCol *rcs, int ncols,
                          int *ref, bool rows, const EvalCtx *ctx) {
    DbError *err = ctx->err;
    for (int i = 0; i < s->norder; i++) {
        Expr *e = s->order[i].e;
        Expr *core = e; /* a column number or alias may carry a COLLATE (SQLite skips it to find them) */
        while (core->kind == EX_COLLATE && core->a) core = core->a;
        ref[i] = -1;
        int64_t num;
        if (term_number(core, &num)) {
            if (num < 1 || num > ncols) {
                return db_error(err, "syntax_error", e->off,
                                "%d%s ORDER BY term out of range - should be between 1 and %d", i + 1, nth(i), ncols);
            }
            ref[i] = (int)num - 1;
        } else if (core->kind == EX_COLUMN && !core->table && !core->star) {
            for (int c = 0; c < ncols; c++) {
                const char *al = rcs[c].alias;
                if (al && ascii_casecmp_n(al, strlen(al), core->name, strlen(core->name)) == 0) {
                    ref[i] = c;
                    break;
                }
            }
        }
        const Expr *x = ref[i] >= 0 ? rcs[ref[i]].e : NULL;
        /* (groups and DISTINCT: a plain column as if it had been named, which for SQLite is no term of GROUP BY's then) */
        if (x && e != core && (rows ? e->coll != expr_collation(x) : x->kind == EX_COLUMN) && under_collation(core, x, ctx)) ref[i] = -1;
        if (ref[i] >= 0) { /* sorted under the COLLATE, else the result expression's collation */
            if (e == core) e->coll = expr_collation(rcs[ref[i]].e);
            continue;
        }
        /* inside an expression, a name that is no column may be a result
         * alias (SQLite: ORDER BY y * -1 with … AS y) */
        BindScope scope = *base;
        scope.aliases = rcs;
        scope.nalias = ncols;
        if (!bind_scoped(e, &scope, err)) return false;
        if (rows && e->kind == EX_COLLATE && e->a->kind == EX_COLUMN && e->a->coll == e->coll) { /* (the collation it has anyway) */
            s->order[i].e = e->a;
            continue;
        }
        /* written out again (ORDER BY vec_distance_cosine(emb, '[…]'), or
         * count(*), next to the same in the result): computed once */
        for (int c = ncols; c-- > 0 && e->kind != EX_COLUMN && e->kind != EX_LITERAL;) { /* (SQLite: the last such one) */
            if (!expr_same_windows(e, rcs[c].e)) continue;
            ref[i] = c;
            break;
        }
    }
    return true;
}

/* The window functions of e (window.c), numbered. */
void window_calls(Expr *e, ExprList *out) {
    if (!e) return;
    if (e->kind == EX_FUNC && e->win) {
        e->win_slot = (int)out->len + 1;
        vec_push(out, e);
        return;
    }
    window_calls(e->a, out);
    window_calls(e->b, out);
    window_calls(e->c, out);
    for (int i = 0; i < e->nargs; i++) window_calls(e->args[i], out);
}

/* The window functions of a query; known: but for those of ORDER BY terms
 * that name a result. */
static void windows_of(const Select *s, ReadySelect *r, Arena *a, bool known) {
    ExprList wins = {0};
    for (int i = 0; i < r->ncols; i++) window_calls(r->rcs[i].e, &wins);
    for (int i = 0; i < s->norder; i++) {
        if (!known || r->ref[i] < 0) window_calls(s->order[i].e, &wins);
    }
    if (wins.len) {
        r->wins.items = arena_alloc(a, sizeof *wins.items * wins.len);
        memcpy(r->wins.items, wins.items, sizeof *wins.items * wins.len);
    }
    r->wins.len = r->wins.cap = wins.len;
    vec_free(&wins);
}

static void window_named(Expr *e) {
    if (!e) return;
    if (e->kind == EX_FUNC && e->win) {
        e->win_named = true;
        return;
    }
    window_named(e->a);
    window_named(e->b);
    window_named(e->c);
    for (int i = 0; i < e->nargs; i++) window_named(e->args[i]);
}

/* What kinds of functions the results and ORDER BY have in them. */
void ready_functions(const Select *s, ReadySelect *r) {
    r->embeds = false;
    for (int i = 0; i < r->ncols && !r->embeds; i++) r->embeds = embed_calls_in(r->rcs[i].e);
    for (int i = 0; i < s->norder && !r->embeds; i++) r->embeds = embed_calls_in(s->order[i].e);
    r->pins = may_pin(s, r->sl, r->rcs, r->ncols);
}

/* Column c of source k as a result column; merged: as `*` shows it if a
 * RIGHT / FULL JOIN's USING merged it (the coalesce), not itself. */
static ResultCol star_column(Arena *a, const SourceList *sl, int k, int c, bool merged, uint32_t off) {
    const Source *src = &sl->src[k];
    ResultCol x = {0};
    x.e = arena_alloc(a, sizeof(Expr));
    x.e->kind = EX_COLUMN;
    x.e->off = off;
    x.e->star = 1 + c;
    x.e->star_src = k;
    x.e->name = src->t->cols[c].name;
    x.e->table = merged && src->using_k && src->using_k[c] ? NULL : src->name;
    x.text = x.alias = src->t->cols[c].name; /* (ORDER BY finds it like an AS name, as in SQLite) */
    return x;
}

/* Appends one result column per column of source k: for * (table NULL),
 * or table.* */
static void expand_source(Arena *a, const SourceList *sl, int k, const char *table, uint32_t off, void *vcols) {
    VEC(ResultCol) *cols = vcols;
    const Source *src = &sl->src[k];
    for (int c = 0; src->flat && c < src->flat->ncols; c++) {
        const ResultCol x = {.e = flat_column(src->flat, c, NULL, off, off, 0), .alias = src->flat->names[c], .text = src->flat->names[c]};
        vec_push(cols, x);
    }
    if (src->flat || src->part) return;
    for (int c = 0; c < src->t->ncols; c++) {
        if (!table && src->hidden && src->hidden[c]) continue;
        if (table && src->from &&
            (src->kind[c] == NEST_ROWID || !src->from[c] || ascii_casecmp_n(table, strlen(table), src->from[c], strlen(src->from[c])))) {
            continue;
        }
        vec_push(cols, star_column(a, sl, k, c, !table, off));
    }
}

static bool uses_name(const FromItem *it, const char *name) {
    for (int u = 0; u < it->nusing; u++) {
        if (ascii_casecmp_n(it->using_cols[u], strlen(it->using_cols[u]), name, strlen(name)) == 0) return true;
    }
    return false;
}

/* The result columns of a bracketed join: everything a name can reach,
 * with the table it is reached by (Select.nest_from, nest_kind). As
 * SQLite's `*` shows them, columns merged by USING or NATURAL come before
 * the others of the table on its left. */
static void expand_nested(Arena *a, Select *s, const SourceList *sl, uint32_t off, void *vcols) {
    VEC(ResultCol) *cols = vcols;
    VEC(const char *) from = {0};
    VEC(unsigned char) kind = {0};
    for (int k = 0; k < sl->n; k++) {
        const Source *src = &sl->src[k];
        const FromItem *next = s->brackets && k + 1 < sl->n ? &s->from[k + 1] : NULL;
        for (int u = 0; next && u < next->nusing; u++) {
            bool before = false;
            for (int j = 1; j <= k && !before; j++) before = uses_name(&s->from[j], next->using_cols[u]);
            for (int j = 0; j <= k && !before; j++) {
                const int c = source_column(&sl->src[j], NULL, next->using_cols[u], 0);
                if (c < 0) continue;
                vec_push(cols, star_column(a, sl, j, c, true, off));
                vec_push(&from, NULL);
                vec_push(&kind, NEST_SEEN);
                break;
            }
        }
        for (int c = 0; c < src->t->ncols; c++) {
            const char *table = src->from ? src->from[c] : *src->name ? src->name : NULL;
            unsigned char as = src->from ? src->kind[c] : NEST_SEEN;
            if (as == NEST_SEEN && s->brackets &&
                ((next && uses_name(next, src->t->cols[c].name)) || (k > 0 && uses_name(&s->from[k], src->t->cols[c].name)))) {
                as = NEST_NAMED;
            }
            if (as == NEST_SEEN && src->hidden && src->hidden[c]) as = NEST_NAMED;
            if (as == NEST_SEEN && src->using_k && src->using_k[c]) {
                vec_push(cols, star_column(a, sl, k, c, true, off));
                vec_push(&from, NULL);
                vec_push(&kind, NEST_SEEN);
                as = NEST_NAMED;
            }
            if (as == NEST_NAMED && !table) continue; /* (nothing can name it) */
            vec_push(cols, star_column(a, sl, k, c, false, off));
            vec_push(&from, table);
            vec_push(&kind, as);
        }
        if (!src->from && !src->t->auto_index && !src->t->norowid) { /* a table's rowid */
            ResultCol x = {0};
            x.e = arena_alloc(a, sizeof(Expr));
            x.e->kind = EX_COLUMN;
            x.e->off = off;
            x.e->name = "rowid";
            x.e->star = 0;
            x.e->table = src->name;
            x.text = "rowid";
            vec_push(cols, x);
            vec_push(&from, src->name);
            vec_push(&kind, NEST_ROWID);
        }
    }
    s->nest_from = arena_alloc(a, sizeof(char *) * (from.len + 1));
    s->nest_kind = arena_alloc(a, kind.len + 1);
    if (from.len) {
        memcpy(s->nest_from, from.items, sizeof(char *) * from.len);
        memcpy(s->nest_kind, kind.items, kind.len);
    }
    vec_free(&from);
    vec_free(&kind);
}

/* Names, affinities and the like of the result columns rcs (for the sink). */
bool ready_columns(Select *s, const RowSink *sink, EvalCtx *ctx, ReadySelect *r) {
    Arena *a = ctx->arena;
    const size_t n = (size_t)r->ncols + 1;
    r->names = arena_alloc(a, sizeof(char *) * n);
    r->affs = arena_alloc(a, sizeof(int) * n);
    r->colls = arena_alloc(a, sizeof(int) * n);
    r->decl = arena_alloc(a, sizeof(char *) * n);
    const Expr **res = arena_alloc(a, sizeof(Expr *) * n);
    for (int i = 0; i < r->ncols; i++) {
        const Expr *e = r->rcs[i].e;
        while (sink->typed && e->kind == EX_COLLATE) e = e->a;
        if (sink->typed && e->kind == EX_SUBQUERY && !check_unrun(ctx, (Expr *)e)) return false;
        e = res[i] = r->rcs[i].e;
        r->names[i] = result_name(&r->rcs[i]);
        r->affs[i] = expr_affinity_of(e);
        r->colls[i] = expr_own_collation(e);
        r->decl[i] = "";
        for (int k = 0; e->kind == EX_COLUMN && e->depth == 0 && k < r->sl->n; k++) {
            const int c = access_level_col(r->sl, k, e);
            const Table *t = r->sl->src[k].t;
            if (c >= 0 && c < t->ncols && t->cols[c].decl_type) r->decl[i] = t->cols[c].decl_type;
        }
    }
    s->res0 = r->ncols > 0 ? r->rcs[0].e : NULL;
    s->res = res;
    s->nres = r->ncols;
    return true;
}

/* The result columns, * written out, and WHERE: bound. */
bool ready_bind(Select *s, EvalCtx *ctx, ReadySelect *r) {
    Arena *a = ctx->arena;
    const SourceList *sl = r->sl;
    DbError *err = ctx->err;
    /* expand * into one expression per column */
    VEC(ResultCol) cols = {0};
    for (int i = 0; i < s->ncols; i++) {
        ResultCol rc = s->cols[i];
        if (rc.e->kind != EX_STAR) {
            vec_push(&cols, rc);
            continue;
        }
        if (sl->n == 0) {
            vec_free(&cols);
            return db_error(err, "syntax_error", rc.e->off, "no tables specified");
        }
        bool found = s->nested;
        if (s->nested) expand_nested(a, s, sl, rc.e->off, &cols);
        for (int k = 0; k < sl->n && !s->nested; k++) {
            const char *q = rc.e->table;
            if (q && !source_named(&sl->src[k], q)) continue;
            if (name_probe && q && name_probe->col < 0 && sl->src[k].t == name_probe->t && !ascii_casecmp_n(q, strlen(q), sl->src[k].t->name, strlen(sl->src[k].t->name))) {
                vec_push(&name_probe->places, rc.e->off);
            }
            expand_source(a, sl, k, q, rc.e->off, &cols);
            found = true;
        }
        if (!found) {
            vec_free(&cols);
            return db_error(err, "no_such_table", rc.e->off, "no such table: %s", rc.e->table);
        }
    }
    r->ncols = (int)cols.len;
    r->rcs = arena_alloc(a, sizeof(ResultCol) * (cols.len + 1));
    if (cols.len) memcpy(r->rcs, cols.items, sizeof(ResultCol) * cols.len);
    vec_free(&cols);

    const BindScope base = {sl, NULL, 0, ctx->parent, s};
    for (int i = 0; i < r->ncols; i++) {
        if (!bind_scoped(r->rcs[i].e, &base, err)) return false;
    }
    s->shown = r->rcs;
    if (s->lead && s->lead_col <= r->ncols) s->lead->e = r->rcs[s->lead_col - 1].e;
    s->nshown = r->ncols;
    const BindScope where_scope = {sl, r->rcs, r->ncols, ctx->parent, s};
    const bool again = s->costly_last;
    if (!again) s->where = costly_last(a, s->where);
    s->costly_last = true;
    if (!bind_scoped(s->where, &where_scope, err) || !agg_check_where(s, s->where, err)) return false;
    EvalCtx in = *ctx;
    in.sel = s;
    in.scope = sl;
    const Expr *was = s->where;
    if (!where_fix(&in, &s->where)) return false;
    if (s->where != was) s->where_was = was, s->where_now = s->where;
    bool flat = false; /* (columns of a folded subquery show what they cost now) */
    for (int k = 0; k < sl->n; k++) flat = flat || sl->src[k].flat;
    if (flat && !again) s->where = costly_last(a, s->where);
    if (!s->where || !s->subs || s->exists_tried) return true;
    return exists_as_in(&in, s, sl, &where_scope);
}

static const Expr *order_expr(const Select *s, const ReadySelect *r, int i) { return r->ref[i] >= 0 ? r->rcs[r->ref[i]].e : s->order[i].e; }

/* ORDER BY n DESC, n: a column that was a term before decides nothing. */
static void drop_repeated(Select *s, const ReadySelect *r) {
    int n = 0;
    for (int i = 0; i < s->norder; i++) {
        const Expr *e = order_expr(s, r, i);
        bool known = false;
        for (int j = 0; j < n && e->kind == EX_COLUMN && !known; j++) {
            const Expr *x = order_expr(s, r, j);
            known = x->kind == EX_COLUMN && x->col == e->col && x->depth == e->depth && x->coll == e->coll;
        }
        if (known) continue;
        s->order[n] = s->order[i];
        r->ref[n++] = r->ref[i];
    }
    s->norder = n;
}

/* A join WHERE t.open = 1 ORDER BY t.open, t.id: the first term decides
 * nothing, and the second one leads (lead.c). (One table: scanorder.c.) */
static void drop_fixed(Select *s, const ReadySelect *r) {
    if (r->sl->n < 2 || !s->where || !reads_large(r->sl)) return;
    int n = 0;
    for (int i = 0; i < s->norder; i++) {
        const Expr *e = order_expr(s, r, i);
        if (e->kind == EX_COLUMN && !e->depth && where_fixes(s->where, e->col) && (n || i + 1 < s->norder)) continue;
        s->order[n] = s->order[i];
        r->ref[n++] = r->ref[i];
    }
    s->norder = n;
}

bool ready_no_values(const Select *s, EvalCtx *ctx, ReadySelect *r) {
    if (s->distinct || r->wins.len || r->grouped) return true; /* (GROUP BY and HAVING may name a result) */
    Expr *one = arena_alloc(ctx->arena, sizeof *one);
    *one = (Expr){.kind = EX_LITERAL, .lit = v_int(1), .konst = true};
    for (int i = 0; i < r->ncols; i++) {
        if (expr_has_subquery(r->rcs[i].e) && !check_unrun(ctx, r->rcs[i].e)) return false; /* (is there what it names?) */
        r->rcs[i].e = one;
    }
    r->ref = NULL;
    r->embeds = false;
    return true;
}

/* Is it an aggregate query, which window functions has it, and which
 * result columns do its ORDER BY terms name? */
bool ready_kind(Select *s, EvalCtx *ctx, ReadySelect *r) {
    /* as SQLite: GROUP BY, HAVING or an aggregate in the result makes the
     * query aggregate; an aggregate in ORDER BY alone is a misuse */
    s->agg_barred = false;
    if (agg_in_subs(s) && !bind_unrun(ctx)) return false;
    s->agg_barred = true; /* (the subqueries that bind from here on are those of WHERE and ON) */
    r->grouped = s->ngroup > 0 || s->having || s->outer_aggs;
    for (int i = 0; i < r->ncols && !r->grouped; i++) r->grouped = has_aggregate(r->rcs[i].e);
    for (int i = 0; i < s->norder && !r->grouped; i++) {
        const Expr *ag = agg_find(s->order[i].e);
        if (ag) {
            db_error(ctx->err, "misuse_of_aggregate", ag->off, "misuse of aggregate: %s()", ag->name);
            db_error_hint(ctx->err, "an aggregate in ORDER BY needs an aggregate query: GROUP BY, or an aggregate in the "
                                    "SELECT list");
            return false;
        }
    }
    windows_of(s, r, ctx->arena, false);
    ready_functions(s, r);
    if (!r->wins.len && !r->grouped && !s->norder && !s->distinct) return true;
    r->ref = arena_alloc(ctx->arena, sizeof(int) * (size_t)(s->norder + 1));
    const BindScope base = {r->sl, NULL, 0, ctx->parent, s};
    const bool ok = resolve_order(s, &base, r->rcs, r->ncols, r->ref, !r->grouped && !r->wins.len && !s->distinct, ctx);
    if (ok) {
        r->pins = may_pin(s, r->sl, r->rcs, r->ncols); /* (the functions in ORDER BY are known now) */
        for (int i = 0; i < s->norder && r->wins.len > 1; i++) {
            if (r->ref[i] >= 0) window_named(r->rcs[r->ref[i]].e);
        }
        if (s->norder && r->wins.len > 1) windows_of(s, r, ctx->arena, true);
        drop_repeated(s, r);
        drop_fixed(s, r);
        if (s->order_idle && !r->wins.len) s->norder = 0;
    }
    if (!s->norder && !r->wins.len && !r->grouped && !s->distinct) r->ref = NULL;
    s->order_ref = r->ref;
    s->ref_order = s->order;
    if (ok && s->distinct && rows_differ(s, r)) {
        s->distinct = false; /* (as parsed again in the next run: prep.h) */
        if (!s->norder && !r->wins.len) r->ref = NULL;
    }
    return ok;
}
