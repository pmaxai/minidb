/* Calls of functions with DISTINCT, ORDER BY, FILTER and OVER, windows, CASE
 * and CAST. */
#include "aggregate.h"
#include "parse_int.h"
#include "catalog.h"
#include "util.h"

#include <stdlib.h>
#include <string.h>

/* After ORDER: BY e [ASC|DESC] [NULLS FIRST|LAST], … → terms in the
 * statement arena (*n of them). */
static OrderTerm *parse_order_by(Parser *p, int *n) {
    VEC(OrderTerm) terms = {0};
    if (!accept_kw(p, "BY")) syntax_error(p, "BY");
    while (!failed(p)) {
        OrderTerm ot = {0};
        ot.e = parse_expr(p, 0);
        if (!ot.e) break;
        if (accept_kw(p, "DESC")) ot.desc = true;
        else accept_kw(p, "ASC");
        if (accept_kw(p, "NULLS")) {
            if (accept_kw(p, "FIRST")) ot.nulls = 1;
            else if (accept_kw(p, "LAST")) ot.nulls = 2;
            else syntax_error(p, "FIRST or LAST");
        }
        vec_push(&terms, ot);
        if (!accept_op(p, ",")) break;
    }
    *n = (int)terms.len;
    OrderTerm *out = arena_alloc(p->a, sizeof(OrderTerm) * (terms.len + 1));
    if (terms.len) memcpy(out, terms.items, sizeof(OrderTerm) * terms.len);
    vec_free(&terms);
    return out;
}

/* UNBOUNDED PRECEDING|FOLLOWING, CURRENT ROW, expr PRECEDING|FOLLOWING */
static void parse_bound(Parser *p, int *kind, Expr **n) {
    if (accept_kw(p, "UNBOUNDED")) {
        if (accept_kw(p, "PRECEDING")) *kind = FB_UNBOUNDED_PRECEDING;
        else if (accept_kw(p, "FOLLOWING")) *kind = FB_UNBOUNDED_FOLLOWING;
        else syntax_error(p, "PRECEDING or FOLLOWING");
        return;
    }
    if (accept_kw(p, "CURRENT")) {
        *kind = FB_CURRENT;
        if (!accept_kw(p, "ROW")) syntax_error(p, "ROW");
        return;
    }
    *n = parse_expr(p, 0);
    if (!*n) return;
    if (accept_kw(p, "PRECEDING")) *kind = FB_PRECEDING;
    else if (accept_kw(p, "FOLLOWING")) *kind = FB_FOLLOWING;
    else syntax_error(p, "PRECEDING or FOLLOWING");
}

/* [ROWS|RANGE|GROUPS {BETWEEN bound AND bound | bound} [EXCLUDE …]] */
static void parse_frame(Parser *p, WindowSpec *w) {
    w->frame_off = p->tok.off;
    if (accept_kw(p, "ROWS")) w->frame = FR_ROWS;
    else if (accept_kw(p, "RANGE")) w->frame = FR_RANGE;
    else if (accept_kw(p, "GROUPS")) w->frame = FR_GROUPS;
    else return;
    w->fend = FB_CURRENT;
    if (accept_kw(p, "BETWEEN")) {
        parse_bound(p, &w->fstart, &w->fstart_n);
        if (!failed(p) && !accept_kw(p, "AND")) syntax_error(p, "AND");
        if (!failed(p)) parse_bound(p, &w->fend, &w->fend_n);
    } else {
        parse_bound(p, &w->fstart, &w->fstart_n);
    }
    if (failed(p) || !accept_kw(p, "EXCLUDE")) return;
    if (accept_kw(p, "NO")) {
        if (!accept_kw(p, "OTHERS")) syntax_error(p, "OTHERS");
    } else if (accept_kw(p, "CURRENT")) {
        w->exclude = FX_CURRENT_ROW;
        if (!accept_kw(p, "ROW")) syntax_error(p, "ROW");
    } else if (accept_kw(p, "GROUP")) {
        w->exclude = FX_GROUP;
    } else if (accept_kw(p, "TIES")) {
        w->exclude = FX_TIES;
    } else {
        syntax_error(p, "NO OTHERS, CURRENT ROW, GROUP or TIES");
    }
}

/* OVER ([PARTITION BY e, …] [ORDER BY e [ASC|DESC] [NULLS FIRST|LAST], …] [frame]) */
WindowSpec *parse_window_spec(Parser *p) {
    if (!expect_op(p, "(")) return NULL;
    WindowSpec *w = arena_alloc(p->a, sizeof *w);
    VEC(Expr *) part = {0};
    const Token *t = &p->tok;
    if (t->kind == TK_QIDENT || (t->kind == TK_IDENT && !tok_is_kw(t, "PARTITION") && !tok_is_kw(t, "ORDER") && !tok_is_kw(t, "ROWS") &&
                                 !tok_is_kw(t, "RANGE") && !tok_is_kw(t, "GROUPS"))) {
        w->base = tok_name(p, t);
        w->base_off = t->off;
        advance(p);
    }
    if (accept_kw(p, "PARTITION")) {
        if (!accept_kw(p, "BY")) syntax_error(p, "BY");
        while (!failed(p)) {
            Expr *x = parse_expr(p, 0);
            if (!x) break;
            vec_push(&part, x);
            if (!accept_op(p, ",")) break;
        }
    }
    if (!failed(p) && accept_kw(p, "ORDER")) w->order = parse_order_by(p, &w->norder);
    if (!failed(p)) parse_frame(p, w);
    if (!failed(p)) expect_op(p, ")");
    w->npart = (int)part.len;
    w->part = arena_alloc(p->a, sizeof(Expr *) * (part.len + 1));
    if (part.len) memcpy(w->part, part.items, sizeof(Expr *) * part.len);
    if (!w->order) w->order = arena_alloc(p->a, sizeof(OrderTerm));
    vec_free(&part);
    return failed(p) ? NULL : w;
}

static bool is_window_function_name(const char *n) {
    static const char *const names[] = {"row_number", "rank", "dense_rank", "percent_rank", "cume_dist", "ntile",
                                        "lag", "lead", "first_value", "last_value", "nth_value", NULL};
    for (int i = 0; names[i]; i++) {
        if (ascii_casecmp_n(n, strlen(n), names[i], strlen(names[i])) == 0) return true;
    }
    return false;
}

/* agg(x) FILTER (WHERE c): for aggregates that skip NULLs this is
 * agg(CASE WHEN c THEN x END) (count(*): count(CASE WHEN c THEN 1 END)),
 * so the call is rewritten so. */
static bool parse_filter(Parser *p, Expr *e) {
    uint32_t at = p->tok.off;
    advance(p); /* FILTER */
    if (!expect_op(p, "(") || !accept_kw(p, "WHERE")) {
        if (!failed(p)) syntax_error(p, "WHERE");
        return false;
    }
    Expr *c = parse_expr(p, 0);
    if (!c || !expect_op(p, ")")) return false;
    AggKind k = aggregate_kind(e);
    if (k == AGG_NONE) {
        if (is_window_function_name(e->name)) {
            db_error(p->err, "syntax_error", at, "FILTER clause may only be used with aggregate window functions");
        } else {
            db_error(p->err, "syntax_error", at, "FILTER may not be used with non-aggregate %s()", e->name);
        }
        return false;
    }
    if (k == AGG_JSON_ARRAY || k == AGG_JSON_OBJECT) { /* (they keep NULLs: the condition goes last) */
        Expr **args = arena_alloc(p->a, sizeof(Expr *) * (size_t)(e->nargs + 2));
        if (e->nargs) memcpy(args, e->args, sizeof(Expr *) * (size_t)e->nargs);
        args[e->nargs++] = c;
        e->args = args;
        e->agg_filter = true;
        return true;
    }
    Expr *w = new_expr(p, EX_CASE, c->off);
    w->nargs = 2;
    w->agg_filter = true;
    w->args = arena_alloc(p->a, sizeof(Expr *) * 3);
    w->args[0] = c;
    if (k == AGG_COUNT_STAR) {
        Expr *one = new_expr(p, EX_LITERAL, at);
        one->lit = v_int(1);
        one->end = at;
        w->args[1] = fin(p, one);
        e->star_arg = false;
        e->nargs = 1;
        e->args = arena_alloc(p->a, sizeof(Expr *) * 2);
    } else {
        w->args[1] = e->args[0];
    }
    w->end = p->prev.off + p->prev.n;
    e->args[0] = fin(p, w);
    return true;
}

static bool named(const char *name, const char *const *names, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (ascii_casecmp_n(name, strlen(name), names[i], strlen(names[i])) == 0) return true;
    }
    return false;
}

/* Does the function put its arguments into a JSON value: a text that another
 * JSON function made as what it stands for, any other text as a string? */
static bool puts_json(const char *name) {
    static const char *const names[] = {"json_array", "json_object", "json_group_array", "json_group_object", "json_set", "json_insert", "json_replace", "json_array_insert", "json_quote",
                                        "jsonb_array", "jsonb_object", "jsonb_group_array", "jsonb_group_object", "jsonb_set", "jsonb_insert", "jsonb_replace", "jsonb_array_insert"};
    return named(name, names, sizeof names / sizeof *names);
}

/* … does it make a JSON text, always? */
static bool makes_json(const Expr *e) {
    static const char *const names[] = {"json", "json_patch", "json_remove", "json_array", "json_object", "json_group_array", "json_group_object", "json_set", "json_insert", "json_replace"};
    return e->kind == EX_FUNC && !e->win && named(e->name, names, sizeof names / sizeof *names);
}

/* Notes in the columns and window functions whose value e may be that this
 * matters there: a column of a subquery has only the text (Expr.json_arg). */
static void json_arg(Expr *e) {
    static const char *const same[] = {"coalesce", "ifnull", "iif", "if", "nullif", "min", "max", "likely", "unlikely", "likelihood"};
    if (e->kind == EX_COLUMN || (e->kind == EX_FUNC && e->win)) {
        e->json_arg = true;
    } else if (e->kind == EX_COLLATE || e->kind == EX_CAST || (e->kind == EX_UNARY && e->op == OP_POS)) {
        json_arg(e->a);
    } else if (e->kind == EX_CASE) {
        for (int i = 1; i < e->nargs; i += 2) json_arg(e->args[i]);
        if (e->b) json_arg(e->b);
    } else if (e->kind == EX_SUBQUERY && e->sub && e->sub->ncols == 1 && e->sub->cols[0].e) {
        json_arg(e->sub->cols[0].e);
    } else if (e->kind == EX_FUNC && named(e->name, same, sizeof same / sizeof *same)) {
        for (int i = 0; i < e->nargs; i++) json_arg(e->args[i]);
    }
}

Expr *parse_function(Parser *p, const Token *name_tok) {
    Expr *e = new_expr(p, EX_FUNC, name_tok->off);
    e->name = tok_name(p, name_tok);
    advance(p); /* ( */
    const int njson = p->njson;
    VEC(Expr *) args = {0};
    if (tok_is_kw(name_tok, "RAISE") && (tok_is_kw(&p->tok, "IGNORE") || tok_is_kw(&p->tok, "ABORT") || tok_is_kw(&p->tok, "FAIL") || tok_is_kw(&p->tok, "ROLLBACK"))) {
        if (!p->in_trigger) {
            db_error(p->err, "syntax_error", name_tok->off, "RAISE() may only be used within a trigger-program");
            db_error_hint(p->err, "expected in CREATE TRIGGER … BEGIN SELECT RAISE(ABORT, 'message') WHERE …; END");
            return NULL;
        }
        Expr *what = new_expr(p, EX_LITERAL, p->tok.off); /* RAISE(IGNORE), RAISE(ABORT | FAIL | ROLLBACK, message) */
        const char *word = tok_name(p, &p->tok);
        what->lit = v_text(word, (uint32_t)strlen(word));
        const bool message = !tok_is_kw(&p->tok, "IGNORE");
        advance(p);
        vec_push(&args, what);
        if (message && expect_op(p, ",")) {
            Expr *text = parse_expr(p, 0);
            if (text) vec_push(&args, text);
        }
    } else if (accept_op(p, "*")) {
        e->star_arg = true;
    } else if (!tok_is_op(&p->tok, ")")) {
        if (accept_kw(p, "DISTINCT")) e->distinct = true;
        else accept_kw(p, "ALL");
        for (;;) {
            Expr *arg = parse_expr(p, 0);
            if (!arg) break;
            vec_push(&args, arg);
            if (!accept_op(p, ",")) break;
        }
        /* aggregate ORDER BY (SQLite 3.44+): group_concat(x, ',' ORDER BY y) */
        if (!failed(p) && accept_kw(p, "ORDER")) e->agg_order = parse_order_by(p, &e->nagg_order);
    }
    if (!failed(p)) expect_op(p, ")");
    if (failed(p)) {
        vec_free(&args);
        return NULL;
    }
    e->nargs = (int)args.len;
    e->args = arena_alloc(p->a, sizeof(Expr *) * (args.len + 1));
    if (args.len) memcpy(e->args, args.items, sizeof(Expr *) * args.len);
    vec_free(&args);
    static const char *const direct[] = {"json_array", "json_object", "json_group_array", "json_group_object"}; /* (func_json.c put) */
    const bool puts = e->nargs && puts_json(e->name), knows = puts && named(e->name, direct, sizeof direct / sizeof *direct);
    for (int i = 0; i < e->nargs && puts; i++) {
        json_arg(e->args[i]);
        if (knows && makes_json(e->args[i])) e->args[i]->json_own = true;
    }
    p->njson += ascii_casecmp_n(e->name, strlen(e->name) < 4 ? strlen(e->name) : 4, "json", 4) == 0;
    if (tok_is_kw(&p->tok, "FILTER")) { /* (only before "(": else an alias) */
        Lexer ahead = p->lx;
        Token next = lexer_next(&ahead);
        if (tok_is_op(&next, "(") && !parse_filter(p, e)) return NULL;
    }
    /* OVER starts a window only before "(" or a window name (not a
     * clause keyword): `abs(x) over FROM t` has the alias over */
    if (tok_is_kw(&p->tok, "OVER")) {
        Lexer ahead = p->lx;
        Token next = lexer_next(&ahead);
        if (tok_is_op(&next, "(")) {
            advance(p);
            if (!(e->win = parse_window_spec(p))) return NULL;
        } else if (is_name(&next) && !tok_is_kw(&next, "WINDOW")) {
            advance(p);
            e->win = arena_alloc(p->a, sizeof *e->win);
            e->win->ref_off = p->tok.off;
            e->win->ref = tok_name(p, &p->tok);
            e->win->order = arena_alloc(p->a, sizeof(OrderTerm));
            advance(p);
        }
    }
    e->end = p->prev.off + p->prev.n;
    if (makes_json(e)) {
        p->json = e;
        p->json_inside = p->njson - njson;
    }
    return e;
}

Expr *parse_case(Parser *p) {
    Expr *e = new_expr(p, EX_CASE, p->tok.off);
    advance(p);
    if (!tok_is_kw(&p->tok, "WHEN")) {
        e->a = parse_expr(p, 0);
        if (!e->a) return NULL;
    }
    VEC(Expr *) args = {0};
    while (accept_kw(p, "WHEN")) {
        Expr *w = parse_expr(p, 0);
        if (!w) break;
        if (!accept_kw(p, "THEN")) {
            syntax_error(p, "THEN");
            break;
        }
        Expr *t = parse_expr(p, 0);
        if (!t) break;
        vec_push(&args, w);
        vec_push(&args, t);
    }
    if (!failed(p) && !args.len) syntax_error(p, "WHEN");
    if (!failed(p) && accept_kw(p, "ELSE")) e->b = parse_expr(p, 0);
    if (!failed(p) && !accept_kw(p, "END")) syntax_error(p, "END");
    if (failed(p)) {
        vec_free(&args);
        return NULL;
    }
    e->nargs = (int)args.len;
    e->args = arena_alloc(p->a, sizeof(Expr *) * (args.len + 1));
    memcpy(e->args, args.items, sizeof(Expr *) * args.len);
    vec_free(&args);
    e->end = p->prev.off + p->prev.n;
    if (e->a) { /* CASE (a, b) WHEN (x, y) …: row values */
        Expr **xs = arena_alloc(p->a, sizeof(Expr *) * (size_t)(e->nargs / 2 + 1));
        xs[0] = e->a;
        for (int i = 0; i + 1 < e->nargs; i += 2) xs[1 + i / 2] = e->args[i];
        if ((e->rown = row_operands(p, xs, 1 + e->nargs / 2, e->off)) < 0) return NULL;
    }
    return e;
}

Expr *parse_cast(Parser *p) {
    Expr *e = new_expr(p, EX_CAST, p->tok.off);
    advance(p);
    if (!expect_op(p, "(")) return NULL;
    e->a = parse_expr(p, 0);
    if (!e->a) return NULL;
    if (!accept_kw(p, "AS")) return syntax_error(p, "AS");
    const char *type = parse_type_name(p);
    if (!expect_op(p, ")")) return NULL;
    e->cast_aff = affinity_of_type(type);
    e->name = type;
    e->end = p->prev.off + p->prev.n;
    return e;
}
