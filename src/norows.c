/* Queries that give no rows whatever their FROM has. Tools ask such a one
 * to see a query's columns: SELECT * FROM (…) WHERE 1 = 0, or LIMIT 0.
 * - LIMIT 0: the query is bound only (Db.dry; select.c run_query).
 * - WHERE: a term that reads no row and is not true (1 = 0, NULL, a
 *   subquery of its own: (SELECT on FROM settings)). sources.c asks here before
 *   it runs subqueries, views, WITH tables and table functions of FROM; they
 *   are bound only. SQLite reads such subqueries row by row, after it has
 *   tested these terms.
 * Memory: the statement's arena. */
#include "ast_copy.h"
#include "catalog.h"
#include "exec_int.h"
#include "narrow_int.h"
#include "select_int.h"
#include "aggregate.h"

#include <string.h>

/* e as parsed: does it name no column outside of its subqueries? */
static bool names_none(const Expr *e) {
    if (!e) return true;
    if (e->kind == EX_COLUMN || e->kind == EX_STAR || e->kind == EX_MATCH || e->win) return false;
    if (!names_none(e->a) || !names_none(e->b) || !names_none(e->c)) return false;
    for (int i = 0; i < e->nargs; i++) {
        if (!names_none(e->args[i])) return false;
    }
    return !e->nagg_order;
}

/* Has it to be run to be opened? */
static bool to_run(Db *db, const FromItem *it) {
    if (it->sub || (it->is_func && !it->lateral)) return true;
    if (it->is_func || it->kept) return false;
    for (size_t i = it->schema || it->real ? 0 : db->ctes.len; i-- > 0;) {
        if (ascii_casecmp_n(db->ctes.items[i]->name, strlen(db->ctes.items[i]->name), it->name, strlen(it->name)) == 0) return !db->ctes.items[i]->table;
    }
    const Table *t = catalog_find(&db->catalog, it->name);
    return t && t->view_sql;
}

/* Term w of s's WHERE, if it reads nothing of FROM nor of queries around s:
 * is it not true? A copy is bound without them, so a term that names one of
 * their columns fails to bind, and is left to the scan like every error. */
static bool never_true(Db *db, const Select *s, Expr *w) {
    DbError err = {0};
    Select none = {.off = s->off};
    const SourceList sl = {0};
    EvalCtx ctx = {.arena = &db->stmt_arena, .err = &err, .subquery = subquery_hook, .db = db, .sel = &none, .scope = &sl};
    Expr *e = ast_copy_expr(ctx.arena, w, NULL, NULL);
    Value v;
    const BindScope scope = {&sl, NULL, 0, NULL, &none};
    if (!bind_scoped(e, &scope, &err) || !agg_check_where(&none, e, &err) || !check_unrun(&ctx, e) || !reads_no_row(&sl, e) || !eval_expr(&ctx, e, &v)) return false;
    if (value_truth(v) != 1) return true;
    const uint32_t off = w->off;
    memset(w, 0, sizeof *w); /* (its subqueries need not run again) */
    w->kind = EX_LITERAL;
    w->off = off;
    w->lit = v_int(1);
    return false;
}

bool limit_none(const Select *s) {
    const Expr *l = s->limit;
    return l && l->kind == EX_LITERAL && l->lit.type == VT_INT && l->lit.u.i == 0;
}

bool no_rows(Db *db, Select *s) {
    if (s->never) return true;
    if (s->never_tried || db->dry || db->plan || db->changing || name_probe) return false;
    if (!s->where) return false;
    bool costly = false;
    for (int k = 0; k < s->nfrom && !costly; k++) costly = to_run(db, &s->from[k]);
    if (!costly) return false;
    s->never_tried = true;
    const Expr *w[AND_TERMS];
    const int n = narrow_terms(s->where, w, 0);
    for (int i = 0; i < n && !s->never; i++) s->never = names_none(w[i]) && never_true(db, s, (Expr *)w[i]);
    return s->never;
}
