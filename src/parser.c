/* Statement parser: queries (SELECT, VALUES, WITH, compounds), INSERT,
 * UPDATE, DELETE and the statement dispatch; CREATE/DROP/ALTER in
 * parse_ddl.c. */
#include "parser.h"
#include "parse_int.h"
#include "catalog.h"
#include "util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool is_reserved_after_expr(const Token *t) {
    static const char *kws[] = {"FROM", "WHERE", "GROUP", "HAVING", "ORDER", "LIMIT",     "UNION",
                                "EXCEPT", "INTERSECT", "OFFSET", "WINDOW", "RETURNING", NULL};
    if (t->n < 5 && !(t->n == 4 && (t->p[0] | 0x20) == 'f')) return false; /* (most names and "=") */
    for (int i = 0; kws[i]; i++) {
        if (tok_is_kw(t, kws[i])) return true;
    }
    return false;
}

/* A table or column name (bare or quoted). */
/* read: the name is only looked up, so a keyword is taken, too: "no such
 * table: order" with the tables there are says more than "near order". */
static bool parse_any_name(Parser *p, const char **name, uint32_t *off, const char *what, bool read) {
    if (!is_name(&p->tok) && p->tok.kind != TK_STRING && !(read && p->tok.kind == TK_IDENT)) return name_error(p, what);
    *off = p->tok.off;
    *name = p->tok.kind == TK_STRING ? string_literal(p, &p->tok).u.s : tok_name(p, &p->tok);
    advance(p);
    return true;
}

bool parse_name(Parser *p, const char **name, uint32_t *off, const char *what) { return parse_any_name(p, name, off, what, false); }

/* [schema.]name. The schemas are SQLite's main (the file's tables) and
 * temp (the process's own); they share one name space here, so the
 * schema is only checked where the table is found. Another schema: with
 * create set it is SQLite's "unknown database x"; else the name becomes
 * "x.name", which no lookup finds, so the error reads as SQLite's. */
bool parse_qualified(Parser *p, QualName *q, const char *what, bool create) {
    memset(q, 0, sizeof *q);
    bool bare = p->tok.kind == TK_IDENT || p->tok.kind == TK_QIDENT;
    if (!parse_any_name(p, &q->name, &q->off, what, !create)) return false;
    q->qual_off = q->off;
    if (!bare || !tok_is_op(&p->tok, ".")) return true;
    const char *sch = q->name;
    uint32_t soff = q->off;
    size_t n = strlen(sch);
    advance(p);
    if (!parse_any_name(p, &q->name, &q->off, what, !create)) return false;
    if (n == 4 && ascii_casecmp_n(sch, 4, "main", 4) == 0) {
        q->schema = 'm';
    } else if (n == 4 && ascii_casecmp_n(sch, 4, "temp", 4) == 0) {
        q->schema = 't';
    } else if (create) {
        db_error(p->err, "syntax_error", soff, "unknown database %s", sch);
        db_error_hint(p->err, "the schemas are main and temp, or leave the name unqualified");
        return false;
    } else {
        size_t m = strlen(q->name);
        char *full = arena_alloc(p->a, n + m + 2);
        memcpy(full, sch, n);
        full[n] = '.';
        memcpy(full + n + 1, q->name, m + 1);
        q->name = full;
        q->off = soff;
    }
    return true;
}

/* Name list "(a, b, ...)" after USING. */
static bool parse_using(Parser *p, FromItem *it) {
    if (!expect_op(p, "(")) return false;
    VEC(const char *) names = {0};
    VEC(uint32_t) offs = {0};
    for (;;) {
        const char *n = NULL;
        uint32_t off = 0;
        if (!parse_name(p, &n, &off, "a column name")) break;
        vec_push(&names, n);
        vec_push(&offs, off);
        if (!accept_op(p, ",")) break;
    }
    if (!failed(p)) expect_op(p, ")");
    it->nusing = (int)names.len;
    it->using_cols = arena_alloc(p->a, sizeof(char *) * (names.len + 1));
    it->using_offs = arena_alloc(p->a, sizeof(uint32_t) * (names.len + 1));
    if (names.len) {
        memcpy(it->using_cols, names.items, sizeof(char *) * names.len);
        memcpy(it->using_offs, offs.items, sizeof(uint32_t) * names.len);
    }
    vec_free(&names);
    vec_free(&offs);
    return !failed(p);
}

bool is_join_word(const Token *t) {
    return tok_is_kw(t, "JOIN") || tok_is_kw(t, "LEFT") || tok_is_kw(t, "INNER") || tok_is_kw(t, "RIGHT") ||
           tok_is_kw(t, "FULL") || tok_is_kw(t, "CROSS") || tok_is_kw(t, "ON") || tok_is_kw(t, "USING") ||
           tok_is_kw(t, "NATURAL") || tok_is_kw(t, "OUTER");
}

void parse_name_read(Parser *p, const char *name) {
    struct NameRead *r = arena_alloc(p->a, sizeof *r);
    *r = (struct NameRead){name, p->reads};
    p->reads = r;
}

/* Cte.reads: by name alone, whichever WITH the name means. */
static void count_reads(const Parser *p) {
    enum { MANY = 200000 };
    int64_t work = 0;
    for (const struct WithList *w = p->withs; w; w = w->next) {
        for (int i = 0; i < w->n; i++) {
            int n = 0;
            for (const struct NameRead *r = p->reads; r && work < MANY; r = r->next, work++) {
                n += ascii_casecmp_n(r->name, strlen(r->name), w->ctes[i].name, strlen(w->ctes[i].name)) == 0;
            }
            if (work < MANY) w->ctes[i].reads = n;
        }
    }
}

static bool parse_from_name(Parser *p, FromItem *it) {
    QualName q;
    if (!parse_qualified(p, &q, "a table name", false)) return false;
    it->name = q.name;
    it->off = q.off;
    it->schema = q.schema;
    it->stored = p->stored;
    parse_name_read(p, q.name);
    return true;
}

static bool parse_from(Parser *p, Select *s);
static bool room_for_query(Parser *p);

/* The first n items of s's FROM as one item: a bracketed join. */
static FromItem nested_item(Parser *p, const FromItem *items, int n) {
    Select *s = arena_alloc(p->a, sizeof(Select));
    s->cols = arena_alloc(p->a, sizeof(ResultCol));
    s->cols[0].e = new_expr(p, EX_STAR, items[0].off);
    s->cols[0].text = "*";
    s->ncols = 1;
    s->nested = true;
    s->nfrom = n;
    s->from = arena_alloc(p->a, sizeof(FromItem) * (size_t)(n + 1));
    memcpy(s->from, items, sizeof(FromItem) * (size_t)n);
    return (FromItem){.name = "(join)", .off = items[0].off, .sub = s};
}

/* [INDEXED BY i | NOT INDEXED] after a table: the index must exist (it is a hint here). */
/* (*name: "" for NOT INDEXED) */
static bool parse_indexed(Parser *p, const char **name, uint32_t *off) {
    if (accept_kw(p, "INDEXED")) {
        if (!accept_kw(p, "BY")) return syntax_error(p, "BY");
        if (!parse_name(p, name, off, "an index name")) return false;
    } else if (tok_is_kw(&p->tok, "NOT")) {
        Lexer save = p->lx;
        Token t = p->tok, prev = p->prev;
        advance(p);
        if (accept_kw(p, "INDEXED")) {
            *name = "";
            *off = t.off;
        } else { /* (not ours: put it back) */
            p->lx = save;
            p->tok = t;
            p->prev = prev;
        }
    }
    return true;
}

/* [AS name] after the table that a statement changes. */
static bool parse_changed_alias(Parser *p, const char **alias) {
    if (!accept_kw(p, "AS")) return true;
    if (!is_name(&p->tok)) return name_error(p, "an alias");
    *alias = tok_name(p, &p->tok);
    advance(p);
    return true;
}

/* One FROM item: [schema.]name [(args)] [[AS] alias], (SELECT …) [[AS]
 * alias] or (item JOIN item …). */
/* The columns of a query in FROM or WITH are called as they are written
 * there (a table's or a view's as the table says: rowid is the INTEGER
 * PRIMARY KEY's name), as in SQLite. */
static void names_as_written(Select *s) {
    for (Select *c = s->compound ? s->compound : s; c; c = s->compound ? c->next : NULL) {
        for (int i = 0; i < c->ncols; i++) {
            ResultCol *rc = &c->cols[i];
            if (!rc->alias && rc->e && rc->e->kind == EX_COLUMN) rc->alias = rc->e->name;
        }
    }
}

bool parse_in_source(Parser *p, FromItem *it) {
    if (!parse_from_name(p, it)) return false;
    if (!accept_op(p, "(")) return true;
    it->is_func = true;
    VEC(Expr *) args = {0};
    if (!tok_is_op(&p->tok, ")")) {
        for (;;) {
            Expr *e = parse_expr(p, 0);
            if (!e) break;
            vec_push(&args, e);
            if (!accept_op(p, ",")) break;
        }
    }
    if (!failed(p)) expect_op(p, ")");
    it->nargs = (int)args.len;
    it->args = arena_alloc(p->a, sizeof(Expr *) * (args.len + 1));
    if (args.len) memcpy(it->args, args.items, sizeof(Expr *) * args.len);
    vec_free(&args);
    return !failed(p);
}

static bool parse_from_item(Parser *p, FromItem *it) {
    if (tok_is_op(&p->tok, "(")) {
        const uint32_t off = p->tok.off;
        advance(p);
        if (tok_is_kw(&p->tok, "SELECT") || tok_is_kw(&p->tok, "VALUES") || tok_is_kw(&p->tok, "WITH")) {
            it->sub = parse_query(p);
            if (it->sub) names_as_written(it->sub);
            if (!it->sub || !expect_op(p, ")")) return false;
            it->name = "(subquery)";
        } else {
            if (p->tok.kind != TK_IDENT && p->tok.kind != TK_QIDENT && !tok_is_op(&p->tok, "(")) return syntax_error(p, "SELECT or a table name");
            if (!room_for_query(p)) return false;
            Select in = {0};
            p->qdepth++;
            const bool ok = parse_from(p, &in) && expect_op(p, ")");
            p->qdepth--;
            if (!ok) return false;
            const FromItem how = *it; /* how it joins what is before it */
            *it = in.nfrom == 1 ? in.from[0] : nested_item(p, in.from, in.nfrom);
            if (in.nfrom > 1) it->sub->brackets = true;
            it->join = how.join;
            it->comma = how.comma;
            it->natural = how.natural;
        }
        it->off = off;
    } else if (!parse_in_source(p, it)) {
        return false;
    }
    if (accept_kw(p, "AS")) {
        if (!is_name(&p->tok)) return name_error(p, "an alias");
        it->alias = tok_name(p, &p->tok);
        advance(p);
    } else if ((is_name(&p->tok) && !is_reserved_after_expr(&p->tok) && !is_join_word(&p->tok) && !tok_is_kw(&p->tok, "INDEXED")) ||
               p->tok.kind == TK_QIDENT) {
        it->alias = tok_name(p, &p->tok);
        advance(p);
    }
    return parse_indexed(p, &it->indexed_by, &it->indexed_by_off);
}

/* FROM item {(, | [INNER|LEFT [OUTER]|CROSS] JOIN) item [ON expr | USING (cols)]} */
static bool parse_from(Parser *p, Select *s) {
    VEC(FromItem) items = {0};
    for (;;) {
        FromItem it = {0};
        if (items.len) {
            it.natural = accept_kw(p, "NATURAL");
            if (!it.natural && accept_op(p, ",")) {
                it.join = JOIN_CROSS;
                it.comma = true;
            } else if (accept_kw(p, "LEFT")) {
                accept_kw(p, "OUTER");
                if (!accept_kw(p, "JOIN")) {
                    syntax_error(p, "JOIN");
                    break;
                }
                it.join = JOIN_LEFT;
            } else if (tok_is_kw(&p->tok, "RIGHT") || tok_is_kw(&p->tok, "FULL")) {
                it.join = tok_is_kw(&p->tok, "RIGHT") ? JOIN_RIGHT : JOIN_FULL;
                advance(p);
                accept_kw(p, "OUTER");
                if (!accept_kw(p, "JOIN")) {
                    syntax_error(p, "JOIN");
                    break;
                }
            } else if (accept_kw(p, "CROSS")) {
                if (!accept_kw(p, "JOIN")) {
                    syntax_error(p, "JOIN");
                    break;
                }
                it.join = JOIN_CROSS;
            } else if (accept_kw(p, "INNER")) {
                if (!accept_kw(p, "JOIN")) {
                    syntax_error(p, "JOIN");
                    break;
                }
            } else if (!accept_kw(p, "JOIN")) {
                break;
            }
        }
        if (!parse_from_item(p, &it)) break;
        if (items.len && accept_kw(p, "ON")) {
            it.on = parse_expr(p, 0);
            if (!it.on) break;
        } else if (items.len && accept_kw(p, "USING")) {
            if (!parse_using(p, &it)) break;
        }
        vec_push(&items, it);
    }
    /* a bracketed join in front is just the first joins */
    if (!failed(p) && items.len && items.items[0].sub && items.items[0].sub->nested && !items.items[0].alias) {
        const Select *in = items.items[0].sub;
        VEC(FromItem) all = {0};
        for (int i = 0; i < in->nfrom; i++) vec_push(&all, in->from[i]);
        for (size_t i = 1; i < items.len; i++) vec_push(&all, items.items[i]);
        vec_free(&items);
        items.items = all.items;
        items.len = all.len;
        items.cap = all.cap;
    }
    /* the rows a RIGHT / FULL JOIN left unmatched come after all others:
     * one such join, at the end; what is before another one is bracketed */
    for (size_t i = 1; i + 1 < items.len && !failed(p); i++) {
        if (items.items[i].join != JOIN_RIGHT && items.items[i].join != JOIN_FULL) continue;
        items.items[0] = nested_item(p, items.items, (int)i + 1);
        for (size_t k = i + 1; k < items.len; k++) items.items[k - i] = items.items[k];
        items.len -= i;
        i = 0;
    }
    s->nfrom = (int)items.len;
    s->from = arena_alloc(p->a, sizeof(FromItem) * (items.len + 1));
    if (items.len) memcpy(s->from, items.items, sizeof(FromItem) * items.len);
    vec_free(&items);
    return !failed(p);
}

/* One SELECT core: result columns through HAVING. */
static bool parse_result_cols(Parser *p, ResultCol **out, int *nout);
static Select *parse_core_rest(Parser *p, Select *s);

static Select *parse_core(Parser *p) {
    Select *s = arena_alloc(p->a, sizeof(Select));
    s->off = p->prev.off;
    if (accept_kw(p, "DISTINCT")) s->distinct = true;
    else accept_kw(p, "ALL");
    if (!parse_result_cols(p, &s->cols, &s->ncols)) return NULL;
    return parse_core_rest(p, s);
}

/* Result columns (SELECT's list, RETURNING): expr [AS alias] | * | t.* */
static bool parse_result_cols(Parser *p, ResultCol **out, int *nout) {
    VEC(ResultCol) cols = {0};
    for (;;) {
        ResultCol rc = {0};
        uint32_t start = p->tok.off;
        if (tok_is_kw(&p->tok, "FROM")) {
            syntax_error(p, "a result column");
            break;
        }
        if (tok_is_op(&p->tok, "*")) {
            rc.e = new_expr(p, EX_STAR, start);
            advance(p);
            /* `SELECT * FORM t`: a star takes no alias */
            if (p->tok.kind == TK_IDENT && !is_reserved_after_expr(&p->tok)) {
                syntax_error(p, "FROM");
                break;
            }
        } else {
            rc.e = parse_expr(p, 0);
            if (!rc.e) break;
        }
        uint32_t end = p->tok.off; /* (a comment behind it belongs to the name, as in SQLite) */
        while (end > start && strchr(" \t\n\r\f\v", p->lx.src[end - 1])) end--;
        rc.text = arena_strndup(p->a, p->lx.src + start, end - start);
        if (accept_kw(p, "AS")) {
            if (!is_name(&p->tok) && p->tok.kind != TK_STRING) {
                name_error(p, "an alias name");
                break;
            }
            rc.alias = p->tok.kind == TK_STRING ? string_literal(p, &p->tok).u.s : tok_name(p, &p->tok);
            advance(p);
        } else if ((is_name(&p->tok) && !is_reserved_after_expr(&p->tok) && !is_join_word(&p->tok) && !tok_is_kw(&p->tok, "INDEXED")) ||
                   p->tok.kind == TK_QIDENT || p->tok.kind == TK_STRING) {
            /* `SELECT a FORM t`: an alias that looks like a misspelled FROM
             * and is followed by a name is reported as that typo */
            Token alias = p->tok;
            rc.alias = p->tok.kind == TK_STRING ? string_literal(p, &p->tok).u.s : tok_name(p, &p->tok);
            advance(p);
            if (alias.kind == TK_IDENT && (p->tok.kind == TK_IDENT || p->tok.kind == TK_QIDENT) &&
                !is_reserved_after_expr(&p->tok) && name_distance(rc.alias, "FROM", 2) <= 2 &&
                ascii_casecmp_n(rc.alias, strlen(rc.alias), "FROM", 4) != 0) {
                p->tok = alias;
                syntax_error(p, "FROM");
                break;
            }
        }
        vec_push(&cols, rc);
        if (!accept_op(p, ",")) break;
    }
    if (failed(p)) {
        vec_free(&cols);
        return false;
    }
    *nout = (int)cols.len;
    *out = arena_alloc(p->a, sizeof(ResultCol) * (cols.len + 1));
    memcpy(*out, cols.items, sizeof(ResultCol) * cols.len);
    vec_free(&cols);
    return true;
}

static Select *parse_core_rest(Parser *p, Select *s) {
    if (accept_kw(p, "FROM") && !parse_from(p, s)) return NULL;
    if (accept_kw(p, "WHERE")) {
        s->where = row_implied_terms(p, parse_expr(p, 0));
        if (!s->where) return NULL;
    }
    if (accept_kw(p, "GROUP")) {
        if (!accept_kw(p, "BY")) return syntax_error(p, "BY");
        VEC(Expr *) g = {0};
        for (;;) {
            Expr *e = parse_expr(p, 0);
            if (!e) break;
            vec_push(&g, e);
            if (!accept_op(p, ",")) break;
        }
        s->ngroup = (int)g.len;
        s->group = arena_alloc(p->a, sizeof(Expr *) * (g.len + 1));
        if (g.len) memcpy(s->group, g.items, sizeof(Expr *) * g.len);
        vec_free(&g);
        if (failed(p)) return NULL;
    }
    if (accept_kw(p, "HAVING")) {
        s->having = parse_expr(p, 0);
        if (!s->having) return NULL;
    }
    if (accept_kw(p, "WINDOW")) {
        VEC(const char *) names = {0};
        VEC(WindowSpec *) specs = {0};
        for (;;) {
            const char *name = NULL;
            uint32_t off = 0;
            if (!parse_name(p, &name, &off, "a window name")) break;
            if (!accept_kw(p, "AS")) {
                syntax_error(p, "AS");
                break;
            }
            WindowSpec *w = parse_window_spec(p);
            if (!w) break;
            vec_push(&names, name);
            vec_push(&specs, w);
            if (!accept_op(p, ",")) break;
        }
        s->nwin = (int)names.len;
        s->win_names = arena_alloc(p->a, sizeof(const char *) * (names.len + 1));
        s->win_specs = arena_alloc(p->a, sizeof(WindowSpec *) * (specs.len + 1));
        if (names.len) memcpy(s->win_names, names.items, sizeof(const char *) * names.len);
        if (specs.len) memcpy(s->win_specs, specs.items, sizeof(WindowSpec *) * specs.len);
        vec_free(&names);
        vec_free(&specs);
        if (failed(p)) return NULL;
    }
    return s;
}

/* ORDER BY … LIMIT … [OFFSET …] of a SELECT or a compound. */
static bool parse_order_limit(Parser *p, Select *s) {
    if (accept_kw(p, "ORDER")) {
        if (!accept_kw(p, "BY")) return syntax_error(p, "BY");
        VEC(OrderTerm) terms = {0};
        for (;;) {
            OrderTerm ot = {0};
            ot.e = parse_expr(p, 0);
            if (!ot.e) break;
            if (accept_kw(p, "COLLATE")) advance(p); /* only BINARY for now */
            if (accept_kw(p, "DESC")) ot.desc = true;
            else accept_kw(p, "ASC");
            if (accept_kw(p, "NULLS")) {
                if (accept_kw(p, "FIRST")) ot.nulls = 1;
                else if (accept_kw(p, "LAST")) ot.nulls = 2;
                else {
                    syntax_error(p, "FIRST or LAST");
                    break;
                }
            }
            vec_push(&terms, ot);
            if (!accept_op(p, ",")) break;
        }
        s->norder = (int)terms.len;
        s->order = arena_alloc(p->a, sizeof(OrderTerm) * (terms.len + 1));
        if (terms.len) memcpy(s->order, terms.items, sizeof(OrderTerm) * terms.len);
        vec_free(&terms);
        if (failed(p)) return false;
    }
    if (accept_kw(p, "LIMIT")) {
        s->limit = parse_expr(p, 0);
        if (!s->limit) return false;
        if (accept_kw(p, "OFFSET")) {
            s->offset = parse_expr(p, 0);
            if (!s->offset) return false;
        } else if (accept_op(p, ",")) {
            /* LIMIT offset, count */
            s->offset = s->limit;
            s->limit = parse_expr(p, 0);
            if (!s->limit) return false;
        }
    }
    return true;
}

/* VALUES (…), (…) core (after VALUES). */
static Select *parse_values_core(Parser *p) {
    Select *s = arena_alloc(p->a, sizeof(Select));
    s->off = p->prev.off;
    VEC(Expr **) rows = {0};
    for (;;) {
        uint32_t row_off = p->tok.off;
        if (!expect_op(p, "(")) break;
        VEC(Expr *) vals = {0};
        for (;;) {
            Expr *e = parse_expr(p, 0);
            if (!e) break;
            vec_push(&vals, e);
            if (!accept_op(p, ",")) break;
        }
        if (!failed(p)) expect_op(p, ")");
        if (!failed(p) && rows.len && (int)vals.len != s->values_len) {
            db_error(p->err, "syntax_error", row_off, "all VALUES must have the same number of terms");
        }
        s->values_len = (int)vals.len;
        Expr **row = arena_alloc(p->a, sizeof(Expr *) * (vals.len + 1));
        if (vals.len) memcpy(row, vals.items, sizeof(Expr *) * vals.len);
        vec_free(&vals);
        if (failed(p)) break;
        vec_push(&rows, row);
        if (!accept_op(p, ",")) break;
    }
    s->nvalues = (int)rows.len;
    s->values = arena_alloc(p->a, sizeof(Expr **) * (rows.len + 1));
    if (rows.len) memcpy(s->values, rows.items, sizeof(Expr **) * rows.len);
    vec_free(&rows);
    return failed(p) ? NULL : s;
}

static Select *parse_compound(Parser *p, Select *s);

Select *parse_select(Parser *p) {
    Select *s = parse_core(p);
    return s ? parse_compound(p, s) : NULL;
}

/* A query after its first keyword: SELECT … or VALUES …. */
static Select *parse_query_after(Parser *p, bool values) {
    Select *s = values ? parse_values_core(p) : parse_core(p);
    return s ? parse_compound(p, s) : NULL;
}

/* The CTE list after WITH; false (error set) on a syntax error. */
static bool parse_with_list(Parser *p, Cte **out, int *nout) {
    bool recursive = accept_kw(p, "RECURSIVE");
    VEC(Cte) ctes = {0};
    for (;;) {
        Cte c = {0};
        uint32_t off = 0;
        if (!parse_name(p, &c.name, &off, "a table name")) break;
        c.recursive = recursive;
        if (accept_op(p, "(")) {
            VEC(const char *) names = {0};
            for (;;) {
                const char *n = NULL;
                if (!parse_name(p, &n, &off, "a column name")) break;
                vec_push(&names, n);
                if (!accept_op(p, ",")) break;
            }
            if (!failed(p)) expect_op(p, ")");
            c.ncols = (int)names.len;
            c.cols = arena_alloc(p->a, sizeof(char *) * (names.len + 1));
            if (names.len) memcpy(c.cols, names.items, sizeof(char *) * names.len);
            vec_free(&names);
            if (failed(p)) break;
        }
        if (!accept_kw(p, "AS")) {
            syntax_error(p, "AS");
            break;
        }
        const bool not = accept_kw(p, "NOT");
        if (not && !tok_is_kw(&p->tok, "MATERIALIZED")) {
            syntax_error(p, "MATERIALIZED");
            break;
        }
        c.stored = accept_kw(p, "MATERIALIZED") && !not;
        if (!expect_op(p, "(")) break;
        c.sel = parse_query(p);
        if (c.sel) names_as_written(c.sel);
        if (!c.sel || !expect_op(p, ")")) break;
        vec_push(&ctes, c);
        if (!accept_op(p, ",")) break;
    }
    *nout = (int)ctes.len;
    *out = arena_alloc(p->a, sizeof(Cte) * (ctes.len + 1));
    if (ctes.len) memcpy(*out, ctes.items, sizeof(Cte) * ctes.len);
    vec_free(&ctes);
    struct WithList *w = arena_alloc(p->a, sizeof *w);
    *w = (struct WithList){*out, *nout, p->withs};
    p->withs = w;
    return !failed(p);
}

static Select *parse_query_in(Parser *p);

static bool room_for_query(Parser *p) {
    if (p->qdepth < PARSER_MAX_QUERY_DEPTH) return true;
    db_error(p->err, "too_complex", p->tok.off, "subqueries nested too deeply");
    db_error_hint(p->err, "the limit is %d queries inside each other; split the query", PARSER_MAX_QUERY_DEPTH);
    return false;
}

/* SELECT, VALUES or WITH … SELECT (nothing consumed yet). */
Select *parse_query(Parser *p) {
    if (!room_for_query(p)) return NULL;
    p->qdepth++;
    int outer = p->qheight;
    p->qheight = 0;
    Select *s = parse_query_in(p);
    /* FROM subqueries and CTEs bind inside the query too: their height
     * counts for it (expression subqueries count again through their node) */
    if (s) s->height = p->qheight;
    if (outer > p->qheight) p->qheight = outer;
    p->qdepth--;
    return s;
}

static Select *parse_query_in(Parser *p) {
    if (accept_kw(p, "SELECT")) return parse_query_after(p, false);
    if (accept_kw(p, "VALUES")) return parse_query_after(p, true);
    if (!accept_kw(p, "WITH")) return syntax_error(p, "SELECT");
    Cte *ctes;
    int n;
    if (!parse_with_list(p, &ctes, &n)) return NULL;
    Select *s = parse_query(p);
    if (s) {
        s->nctes = n;
        s->ctes = ctes;
    }
    return s;
}

static Select *parse_compound(Parser *p, Select *s) {
    Select *tail = s; /* (its last core in the end) */
    for (;;) {
        CompoundOp op;
        if (accept_kw(p, "UNION")) op = accept_kw(p, "ALL") ? CO_UNION_ALL : CO_UNION;
        else if (accept_kw(p, "INTERSECT")) op = CO_INTERSECT;
        else if (accept_kw(p, "EXCEPT")) op = CO_EXCEPT;
        else break;
        Select *n;
        if (accept_kw(p, "SELECT")) n = parse_core(p);
        else if (accept_kw(p, "VALUES")) n = parse_values_core(p);
        else return syntax_error(p, "SELECT");
        if (!n) return NULL;
        tail->next = n;
        tail->next_op = op;
        tail = n;
    }
    if (tail->values && (tok_is_kw(&p->tok, "ORDER") || tok_is_kw(&p->tok, "LIMIT"))) { /* (as in SQLite's grammar) */
        syntax_error(p, "the end of the query");
        db_error_hint(p->err, "VALUES takes no %s here: write SELECT * FROM (VALUES …) %s …", tok_is_kw(&p->tok, "ORDER") ? "ORDER BY" : "LIMIT",
                      tok_is_kw(&p->tok, "ORDER") ? "ORDER BY" : "LIMIT");
        return NULL;
    }
    if (s->next) {
        /* the compound's ORDER BY and LIMIT apply to the combined rows */
        Select *w = arena_alloc(p->a, sizeof(Select));
        w->compound = s;
        s = w;
    }
    if (!parse_order_limit(p, s)) return NULL;
    return s;
}

/* SET assignments: col = expr, or (col, …) = row value (a parenthesized
 * list of as many values, or a subquery with as many columns: each column
 * gets its own node on the shared subquery). Returns their number, -1
 * after an error; the arrays live in the statement arena. */
static int parse_assignments(Parser *p, const char ***cols_out, uint32_t **offs_out, Expr ***exprs_out) {
    VEC(const char *) cols = {0};
    VEC(uint32_t) offs = {0};
    VEC(Expr *) exprs = {0};
    for (;;) {
        const char *n = NULL;
        uint32_t off = 0;
        if (accept_op(p, "(")) { /* (a, b) = … */
            size_t first = cols.len;
            for (;;) {
                if (!parse_name(p, &n, &off, "a column name")) break;
                vec_push(&cols, n);
                vec_push(&offs, off);
                if (!accept_op(p, ",")) break;
            }
            if (failed(p) || !expect_op(p, ")") || !expect_op(p, "=")) break;
            int k = (int)(cols.len - first);
            uint32_t at = p->tok.off;
            Expr *e = parse_expr(p, 0);
            if (!e) break;
            if (e->kind == EX_ROW && e->nargs == k) {
                for (int i = 0; i < k; i++) vec_push(&exprs, e->args[i]);
            } else if (e->kind == EX_SUBQUERY) {
                for (int i = 0; i < k; i++) {
                    Expr *c = i ? new_expr(p, EX_SUBQUERY, e->off) : e;
                    if (i) *c = *e;
                    c->rown = k;
                    c->subcol = i;
                    c->setrow = true;
                    vec_push(&exprs, c);
                }
            } else if (k == 1 && e->kind != EX_ROW) {
                vec_push(&exprs, e);
            } else {
                db_error(p->err, "syntax_error", at, "%d columns assigned %d values", k, e->kind == EX_ROW ? e->nargs : 1);
                db_error_hint(p->err, "give as many values as columns: SET (a, b) = (1, 2)");
                break;
            }
        } else {
            if (!parse_name(p, &n, &off, "a column name")) break;
            if (!expect_op(p, "=")) break;
            Expr *e = parse_expr(p, 0);
            if (!e) break;
            vec_push(&cols, n);
            vec_push(&offs, off);
            vec_push(&exprs, e);
        }
        if (!accept_op(p, ",")) break;
    }
    int n = (int)cols.len;
    *cols_out = arena_alloc(p->a, sizeof(char *) * (cols.len + 1));
    *offs_out = arena_alloc(p->a, sizeof(uint32_t) * (cols.len + 1));
    *exprs_out = arena_alloc(p->a, sizeof(Expr *) * (cols.len + 1));
    if (!failed(p) && n) {
        memcpy(*cols_out, cols.items, sizeof(char *) * cols.len);
        memcpy(*offs_out, offs.items, sizeof(uint32_t) * cols.len);
        memcpy(*exprs_out, exprs.items, sizeof(Expr *) * cols.len);
    }
    vec_free(&cols);
    vec_free(&offs);
    vec_free(&exprs);
    return failed(p) ? -1 : n;
}

OnConflict parse_conflict_action(Parser *p) {
    static const struct {
        const char *word;
        OnConflict oc;
    } actions[] = {{"IGNORE", OC_IGNORE}, {"REPLACE", OC_REPLACE}, {"ABORT", OC_ABORT}, {"FAIL", OC_FAIL}, {"ROLLBACK", OC_ROLLBACK}};
    for (size_t i = 0; i < sizeof actions / sizeof *actions; i++) {
        if (accept_kw(p, actions[i].word)) return actions[i].oc;
    }
    syntax_error(p, "IGNORE, REPLACE, ABORT, FAIL or ROLLBACK");
    return OC_NONE;
}

static Update *parse_update(Parser *p) {
    Update *u = arena_alloc(p->a, sizeof(Update));
    if (accept_kw(p, "OR")) {
        if ((u->conflict = parse_conflict_action(p)) == OC_NONE) return NULL;
    }
    QualName q;
    if (!parse_qualified(p, &q, "a table name", false)) return NULL;
    u->table = q.name, u->table_off = q.off, u->schema = q.schema;
    if (!parse_changed_alias(p, &u->alias) || !parse_indexed(p, &u->indexed_by, &u->indexed_by_off)) return NULL;
    if (!accept_kw(p, "SET")) return syntax_error(p, "SET");
    if ((u->n = parse_assignments(p, &u->cols, &u->col_offs, &u->exprs)) < 0) return NULL;
    if (accept_kw(p, "FROM")) { /* UPDATE … FROM (SQLite 3.33+) */
        u->from = arena_alloc(p->a, sizeof(Select));
        if (!parse_from(p, u->from)) return NULL;
    }
    if (accept_kw(p, "WHERE")) {
        u->where = row_implied_terms(p, parse_expr(p, 0));
        if (!u->where) return NULL;
    }
    return u;
}

static Delete *parse_delete(Parser *p) {
    Delete *d = arena_alloc(p->a, sizeof(Delete));
    if (!accept_kw(p, "FROM")) return syntax_error(p, "FROM");
    QualName q;
    if (!parse_qualified(p, &q, "a table name", false)) return NULL;
    d->table = q.name, d->table_off = q.off, d->schema = q.schema;
    if (!parse_changed_alias(p, &d->alias) || !parse_indexed(p, &d->indexed_by, &d->indexed_by_off)) return NULL;
    if (accept_kw(p, "WHERE")) {
        d->where = row_implied_terms(p, parse_expr(p, 0));
        if (!d->where) return NULL;
    }
    return d;
}

/* After INSERT (replace = false) or REPLACE (replace = true). */
static Insert *parse_insert(Parser *p, bool replace) {
    Insert *ins = arena_alloc(p->a, sizeof(Insert));
    if (replace) {
        ins->conflict = OC_REPLACE;
    } else if (accept_kw(p, "OR")) {
        if ((ins->conflict = parse_conflict_action(p)) == OC_NONE) return NULL;
    }
    if (!accept_kw(p, "INTO")) return syntax_error(p, "INTO");
    QualName q;
    if (!parse_qualified(p, &q, "a table name", false)) return NULL;
    ins->table = q.name, ins->table_off = q.off, ins->schema = q.schema;
    if (!parse_changed_alias(p, &ins->alias)) return NULL;
    if (accept_op(p, "(")) {
        VEC(const char *) names = {0};
        VEC(uint32_t) offs = {0};
        for (;;) {
            const char *n = NULL;
            uint32_t off = 0;
            if (!parse_name(p, &n, &off, "a column name")) break;
            vec_push(&names, n);
            vec_push(&offs, off);
            if (!accept_op(p, ",")) break;
        }
        if (!failed(p)) expect_op(p, ")");
        ins->ncols = (int)names.len;
        ins->cols = arena_alloc(p->a, sizeof(char *) * (names.len + 1));
        ins->col_offs = arena_alloc(p->a, sizeof(uint32_t) * (names.len + 1));
        if (names.len) {
            memcpy(ins->cols, names.items, sizeof(char *) * names.len);
            memcpy(ins->col_offs, offs.items, sizeof(uint32_t) * names.len);
        }
        vec_free(&names);
        vec_free(&offs);
        if (failed(p)) return NULL;
    }
    if (tok_is_kw(&p->tok, "SELECT") || tok_is_kw(&p->tok, "WITH")) {
        ins->select_off = p->tok.off;
        ins->select = parse_query(p);
        return ins->select ? ins : NULL;
    }
    if (!ins->cols && accept_kw(p, "DEFAULT")) {
        /* DEFAULT VALUES: one row with no values, every column defaulted */
        if (!accept_kw(p, "VALUES")) return syntax_error(p, "VALUES");
        ins->cols = arena_alloc(p->a, sizeof(char *));
        ins->col_offs = arena_alloc(p->a, sizeof(uint32_t));
        ins->nrows = 1;
        ins->rows = arena_alloc(p->a, sizeof(Expr **));
        ins->rows[0] = arena_alloc(p->a, sizeof(Expr *));
        return ins;
    }
    if (!accept_kw(p, "VALUES")) return syntax_error(p, "VALUES, SELECT or DEFAULT VALUES");
    VEC(Expr **) rows = {0};
    VEC(Value *) lits = {0};
    VEC(Value) lv = {0}; /* one row's literals, reused */
    bool any_lit = false;
    Value fast[64];
    for (;;) {
        uint32_t row_off = p->tok.off;
        int nf = parse_literal_row(p, fast, 64); /* (the commonest rows, without tokens) */
        if (nf >= 0) {
            if (rows.len && nf != ins->row_len) {
                db_error(p->err, "syntax_error", row_off, "all VALUES must have the same number of terms");
                break;
            }
            ins->row_len = nf;
            Value *row = arena_alloc_raw(p->a, sizeof(Value) * ((size_t)nf + 1));
            memcpy(row, fast, sizeof(Value) * (size_t)nf);
            vec_push(&rows, NULL);
            vec_push(&lits, row);
            any_lit = true;
            if (!accept_op(p, ",")) break;
            continue;
        }
        if (!expect_op(p, "(")) break;
        /* a row of plain literals becomes values, no Expr nodes (472 bytes
         * each, zeroed): 1M-row INSERT loads spent ~15% there */
        Parser save = *p;
        lv.len = 0;
        bool plain = true;
        for (;;) {
            Value v;
            if (!parse_plain_literal(p, &v)) {
                plain = false;
                break;
            }
            vec_push(&lv, v);
            if (!accept_op(p, ",")) break;
        }
        if (plain && tok_is_op(&p->tok, ")") && !failed(p)) {
            advance(p);
            if (rows.len && (int)lv.len != ins->row_len) {
                db_error(p->err, "syntax_error", row_off, "all VALUES must have the same number of terms");
                break;
            }
            ins->row_len = (int)lv.len;
            Value *row = arena_alloc_raw(p->a, sizeof(Value) * (lv.len + 1));
            if (lv.len) memcpy(row, lv.items, sizeof(Value) * lv.len);
            vec_push(&rows, NULL);
            vec_push(&lits, row);
            any_lit = true;
            if (!accept_op(p, ",")) break;
            continue;
        }
        *p = save;
        VEC(Expr *) vals = {0};
        for (;;) {
            Expr *e = parse_expr(p, 0);
            if (!e) break;
            vec_push(&vals, e);
            if (!accept_op(p, ",")) break;
        }
        if (!failed(p)) expect_op(p, ")");
        if (!failed(p) && rows.len && (int)vals.len != ins->row_len) {
            db_error(p->err, "syntax_error", row_off, "all VALUES must have the same number of terms");
        }
        ins->row_len = (int)vals.len;
        Expr **row = arena_alloc(p->a, sizeof(Expr *) * (vals.len + 1));
        if (vals.len) memcpy(row, vals.items, sizeof(Expr *) * vals.len);
        vec_free(&vals);
        if (failed(p)) break;
        vec_push(&rows, row);
        vec_push(&lits, NULL);
        if (!accept_op(p, ",")) break;
    }
    vec_free(&lv);
    if (failed(p)) {
        vec_free(&rows);
        vec_free(&lits);
        return NULL;
    }
    ins->nrows = (int)rows.len;
    ins->rows = arena_alloc(p->a, sizeof(Expr **) * (rows.len + 1));
    memcpy(ins->rows, rows.items, sizeof(Expr **) * rows.len);
    if (any_lit) {
        ins->lits = arena_alloc(p->a, sizeof(Value *) * (lits.len + 1));
        memcpy(ins->lits, lits.items, sizeof(Value *) * lits.len);
    }
    vec_free(&rows);
    vec_free(&lits);
    return ins;
}

/* ON CONFLICT [(cols) [WHERE …]] DO NOTHING | DO UPDATE SET … [WHERE …],
 * one or more, after INSERT's rows. */
static bool parse_upserts(Parser *p, Insert *ins) {
    VEC(Upsert) ups = {0};
    while (tok_is_kw(&p->tok, "ON")) {
        Upsert u = {0};
        u.off = p->tok.off;
        advance(p);
        if (!accept_kw(p, "CONFLICT")) {
            syntax_error(p, "CONFLICT");
            break;
        }
        if (accept_op(p, "(")) {
            VEC(const char *) names = {0};
            VEC(uint32_t) offs = {0};
            for (;;) {
                const char *n = NULL;
                uint32_t off = 0;
                if (!parse_name(p, &n, &off, "a column name")) break;
                vec_push(&names, n);
                vec_push(&offs, off);
                if (accept_kw(p, "COLLATE")) { /* (the column's own collation decides here) */
                    const char *cn;
                    uint32_t co;
                    if (!parse_name(p, &cn, &co, "a collation name")) break;
                }
                if (!accept_kw(p, "ASC")) accept_kw(p, "DESC");
                if (!accept_op(p, ",")) break;
            }
            if (!failed(p)) expect_op(p, ")");
            u.ntarget = (int)names.len;
            u.target = arena_alloc(p->a, sizeof(char *) * (names.len + 1));
            u.target_offs = arena_alloc(p->a, sizeof(uint32_t) * (names.len + 1));
            if (names.len) {
                memcpy(u.target, names.items, sizeof(char *) * names.len);
                memcpy(u.target_offs, offs.items, sizeof(uint32_t) * names.len);
            }
            vec_free(&names);
            vec_free(&offs);
            if (failed(p)) break;
            if (accept_kw(p, "WHERE") && !parse_expr(p, 0)) break; /* (a partial index's WHERE) */
        }
        if (!accept_kw(p, "DO")) {
            syntax_error(p, "DO");
            break;
        }
        if (accept_kw(p, "NOTHING")) {
            vec_push(&ups, u);
            continue;
        }
        if (!accept_kw(p, "UPDATE")) {
            syntax_error(p, "NOTHING or UPDATE");
            break;
        }
        if (!accept_kw(p, "SET")) {
            syntax_error(p, "SET");
            break;
        }
        u.do_update = true;
        if ((u.n = parse_assignments(p, &u.cols, &u.col_offs, &u.exprs)) < 0) break;
        if (accept_kw(p, "WHERE") && !(u.where = parse_expr(p, 0))) break;
        vec_push(&ups, u);
    }
    for (size_t i = 0; i < ups.len; i++) ups.items[i].alias = ins->alias;
    if (!failed(p) && ups.len) {
        ins->nups = (int)ups.len;
        ins->ups = arena_alloc(p->a, sizeof(Upsert) * ups.len);
        memcpy(ins->ups, ups.items, sizeof(Upsert) * ups.len);
    }
    vec_free(&ups);
    return !failed(p);
}

Expr *parse_expression(Arena *a, const char *src, size_t len, DbError *err) {
    Parser p = {0};
    p.a = a;
    p.err = err;
    lexer_init(&p.lx, src, len);
    advance(&p);
    Expr *e = parse_expr(&p, 0);
    if (e && p.tok.kind != TK_EOF) return syntax_error(&p, "end of expression");
    return e;
}

/* PRAGMA's name and value, after the keyword. */
static PragmaStmt *parse_pragma(Parser *p) {
    PragmaStmt *pr = arena_alloc(p->a, sizeof *pr);
    if (!parse_name(p, &pr->name, &pr->name_off, "a pragma name")) return NULL;
    if (accept_op(p, ".")) {
        const char *in = pr->name;
        const uint32_t off = pr->name_off;
        if (!parse_name(p, &pr->name, &pr->name_off, "a pragma name")) return NULL;
        pr->schema = ascii_casecmp_n(in, strlen(in), "main", 4) == 0 ? 'm' : ascii_casecmp_n(in, strlen(in), "temp", 4) == 0 ? 't' : 0;
        if (!pr->schema) {
            db_error(p->err, "syntax_error", off, "unknown database %s", in);
            db_error_hint(p->err, "the schemas are main and temp, or leave the name unqualified");
            return NULL;
        }
    }
    bool paren = false;
    if (accept_op(p, "=") || (paren = accept_op(p, "("))) {
        pr->has_value = true;
        pr->value_off = p->tok.off;
        Token t = p->tok;
        bool literal = tok_is_kw(&t, "NULL") || tok_is_kw(&t, "TRUE") || tok_is_kw(&t, "FALSE");
        if ((t.kind == TK_IDENT && !literal) || t.kind == TK_QIDENT) {
            pr->is_name = true;
            pr->name_value = tok_name(p, &t);
            advance(p);
        } else {
            pr->value = parse_expr(p, 0);
            if (!pr->value) return NULL;
        }
        if (paren && !expect_op(p, ")")) return NULL;
    }
    return pr;
}

static Stmt *parse_statement_p(Parser *pp);

Stmt *parse_statement(Arena *a, const char *src, size_t len, DbError *err) {
    return parse_statement_params(a, src, len, NULL, err);
}

Stmt *parse_kept(Arena *a, const char *text, bool temp, DbError *err) {
    Parser p = {.a = a, .err = err, .stored = !temp};
    lexer_init(&p.lx, text, strlen(text));
    Stmt *st = parse_statement_p(&p);
    if (st) count_reads(&p);
    return st;
}

/* Is the CREATE at p->tok followed by [TEMP|TEMPORARY] word? (lexer peek) */
static bool create_ahead(Parser *p, const char *word) {
    Lexer lx = p->lx;
    Token t = lexer_next(&lx);
    if (tok_is_kw(&t, "TEMP") || tok_is_kw(&t, "TEMPORARY")) t = lexer_next(&lx);
    return tok_is_kw(&t, word);
}

static bool is_query_start_tok(const Token *t) {
    return tok_is_kw(t, "SELECT") || tok_is_kw(t, "VALUES") || tok_is_kw(t, "WITH");
}

Stmt *parse_statement_params(Arena *a, const char *src, size_t len, const Params *params, DbError *err) {
    Parser p = {0};
    p.a = a;
    p.err = err;
    p.params = params;
    lexer_init(&p.lx, src, len);
    Stmt *st = parse_statement_p(&p);
    if (!st) return NULL;
    count_reads(&p);
    st->nparams = p.param_max;
    if (p.param_max && (st->kind == ST_CREATE_TABLE || st->kind == ST_CREATE_INDEX ||
                        st->kind == ST_CREATE_VECTOR_INDEX || st->kind == ST_ALTER_TABLE)) {
        db_error(err, "syntax_error", st->off, "parameters are not allowed in schema statements");
        db_error_hint(err, "write the values into the CREATE or ALTER statement itself");
        return NULL;
    }
    if (params && !params->names && !params->all_null && !params->sites && params->n != p.param_max) {
        db_error(err, "wrong_argument_count", st->off, "the statement has %d parameter%s, %d value%s given",
                 p.param_max, p.param_max == 1 ? "" : "s", params->n, params->n == 1 ? "" : "s");
        db_error_hint(err, "expected %d value%s in \"params\"", p.param_max, p.param_max == 1 ? "" : "s");
        return NULL;
    }
    return st;
}

static Stmt *parse_statement_p(Parser *p) {
    advance(p);
    while (accept_op(p, ";")) {}
    if (p->tok.kind == TK_EOF) return NULL;
    Stmt *st = parse_one(p);
    if (!st) return NULL;
    while (accept_op(p, ";")) {}
    if (p->tok.kind != TK_EOF) return syntax_error(p, "end of statement");
    return st;
}

Stmt *parse_one(Parser *p) {
    Arena *a = p->a;
    Stmt *st = arena_alloc(a, sizeof(Stmt));
    st->off = p->tok.off;
    if (accept_kw(p, "EXPLAIN")) {
        st->explain = true;
        if (accept_kw(p, "QUERY") && !accept_kw(p, "PLAN")) return syntax_error(p, "PLAN");
    }
    if (accept_kw(p, "WITH")) {
        /* WITH … in front of INSERT, UPDATE or DELETE: the CTEs belong to
         * the statement; in front of a query, to the query. */
        if (!parse_with_list(p, &st->ctes, &st->nctes)) return NULL;
        if (tok_is_kw(&p->tok, "SELECT") || tok_is_kw(&p->tok, "VALUES") || tok_is_kw(&p->tok, "WITH")) {
            st->kind = ST_SELECT;
            st->select = parse_query(p);
            if (!st->select) return NULL;
            if (!st->select->nctes) {
                st->select->ctes = st->ctes;
                st->select->nctes = st->nctes;
                st->nctes = 0;
            }
            goto done;
        }
        if (!tok_is_kw(&p->tok, "INSERT") && !tok_is_kw(&p->tok, "REPLACE") && !tok_is_kw(&p->tok, "UPDATE") &&
            !tok_is_kw(&p->tok, "DELETE")) {
            return syntax_error(p, "SELECT, INSERT, UPDATE or DELETE");
        }
    }
    if (tok_is_kw(&p->tok, "SELECT") || tok_is_kw(&p->tok, "VALUES") || tok_is_kw(&p->tok, "WITH")) {
        st->kind = ST_SELECT;
        st->select = parse_query(p);
        if (!st->select) return NULL;
    } else if (tok_is_kw(&p->tok, "CREATE") && p->lx.pos < p->lx.len && create_ahead(p, "VIEW")) {
        /* CREATE [TEMP] VIEW [IF NOT EXISTS] name [(cols)] AS select */
        advance(p);
        const bool temp = accept_kw(p, "TEMP") || accept_kw(p, "TEMPORARY");
        advance(p); /* VIEW */
        st->kind = ST_CREATE_VIEW;
        ViewDef *v = st->view = arena_alloc(a, sizeof(ViewDef));
        if (accept_kw(p, "IF")) {
            if (!accept_kw(p, "NOT") || !accept_kw(p, "EXISTS")) return syntax_error(p, "NOT EXISTS");
            v->if_not_exists = true;
        }
        QualName q;
        if (!parse_qualified(p, &q, "a view name", true)) return NULL;
        v->name = q.name, v->name_off = q.off;
        if (temp && q.schema) {
            db_error(p->err, "syntax_error", q.qual_off, "temporary table name must be unqualified");
            db_error_hint(p->err, "CREATE TEMP VIEW name, or CREATE VIEW temp.name");
            return NULL;
        }
        v->temp = temp || q.schema == 't';
        if (accept_op(p, "(")) {
            VEC(const char *) names = {0};
            VEC(uint32_t) offs = {0};
            for (;;) {
                const char *n = NULL;
                uint32_t off = 0;
                if (!parse_name(p, &n, &off, "a column name")) break;
                vec_push(&names, n);
                vec_push(&offs, off);
                if (!accept_op(p, ",")) break;
            }
            if (!failed(p)) expect_op(p, ")");
            v->ncols = (int)names.len;
            v->cols = arena_alloc(a, sizeof(char *) * (names.len + 1));
            v->col_offs = arena_alloc(a, sizeof(uint32_t) * (names.len + 1));
            if (names.len) {
                memcpy(v->cols, names.items, sizeof(char *) * names.len);
                memcpy(v->col_offs, offs.items, sizeof(uint32_t) * names.len);
            }
            vec_free(&names);
            vec_free(&offs);
            if (failed(p)) return NULL;
        }
        if (!accept_kw(p, "AS")) return syntax_error(p, "AS");
        if (!is_query_start_tok(&p->tok)) return syntax_error(p, "SELECT");
        v->select = parse_query(p);
        if (!v->select) return NULL;
    } else if (tok_is_kw(&p->tok, "CREATE") && p->lx.pos < p->lx.len && create_ahead(p, "TRIGGER")) {
        advance(p);
        const bool temp = accept_kw(p, "TEMP") || accept_kw(p, "TEMPORARY");
        advance(p); /* TRIGGER */
        st->kind = ST_CREATE_TRIGGER;
        st->trigger = parse_create_trigger(p, temp);
        if (!st->trigger) return NULL;
    } else if (accept_kw(p, "CREATE")) {
        if (accept_kw(p, "BRANCH")) {
            st->kind = ST_CREATE_BRANCH;
            st->branch = arena_alloc(a, sizeof(BranchStmt));
            if (!parse_name(p, &st->branch->name, &st->branch->name_off, "a branch name")) return NULL;
            if (accept_kw(p, "FROM") &&
                !parse_name(p, &st->branch->from, &st->branch->from_off, "a branch name")) {
                return NULL;
            }
            goto done;
        }
        if (accept_kw(p, "VECTOR")) {
            if (!accept_kw(p, "INDEX")) return syntax_error(p, "INDEX");
            st->kind = ST_CREATE_VECTOR_INDEX;
            st->vindex = parse_vector_index(p);
            if (!st->vindex) return NULL;
            goto done;
        }
        if (accept_kw(p, "VIRTUAL")) {
            if (!accept_kw(p, "TABLE")) return syntax_error(p, "TABLE");
            st->kind = ST_CREATE_TABLE;
            st->create = parse_create_virtual(p);
            if (!st->create) return NULL;
            goto done;
        }
        bool unique = accept_kw(p, "UNIQUE");
        if (accept_kw(p, "INDEX")) {
            st->kind = ST_CREATE_INDEX;
            st->index = parse_index(p, unique, st->off);
            if (!st->index) return NULL;
            goto done;
        }
        if (unique) return syntax_error(p, "INDEX");
        bool temp = accept_kw(p, "TEMP") || accept_kw(p, "TEMPORARY");
        if (!accept_kw(p, "TABLE")) return syntax_error(p, "TABLE or INDEX");
        st->kind = ST_CREATE_TABLE;
        st->create = parse_create_table(p);
        if (!st->create) return NULL;
        if (temp && st->create->schema == 'm') {
            db_error(p->err, "syntax_error", st->create->name_off, "temporary table name must be unqualified");
            db_error_hint(p->err, "CREATE TEMP TABLE name, or CREATE TABLE temp.name");
            return NULL;
        }
        st->create->temp |= temp;
    } else if (accept_kw(p, "BEGIN")) {
        st->kind = ST_BEGIN;
        if (!accept_kw(p, "DEFERRED") && !accept_kw(p, "IMMEDIATE")) accept_kw(p, "EXCLUSIVE");
        accept_kw(p, "TRANSACTION");
    } else if (accept_kw(p, "COMMIT") || accept_kw(p, "END")) {
        st->kind = ST_COMMIT;
        accept_kw(p, "TRANSACTION");
    } else if (accept_kw(p, "ROLLBACK")) {
        st->kind = ST_ROLLBACK;
        accept_kw(p, "TRANSACTION");
        if (accept_kw(p, "TO")) {
            st->kind = ST_ROLLBACK_TO;
            accept_kw(p, "SAVEPOINT");
            if (!parse_name(p, &st->sp_name, &st->sp_off, "a savepoint name")) return NULL;
        }
    } else if (accept_kw(p, "SAVEPOINT")) {
        st->kind = ST_SAVEPOINT;
        if (!parse_name(p, &st->sp_name, &st->sp_off, "a savepoint name")) return NULL;
    } else if (accept_kw(p, "RELEASE")) {
        st->kind = ST_RELEASE;
        accept_kw(p, "SAVEPOINT");
        if (!parse_name(p, &st->sp_name, &st->sp_off, "a savepoint name")) return NULL;
    } else if (accept_kw(p, "ALTER")) {
        if (!accept_kw(p, "TABLE")) return syntax_error(p, "TABLE");
        st->kind = ST_ALTER_TABLE;
        st->alter = parse_alter(p);
        if (!st->alter) return NULL;
    } else if (accept_kw(p, "USE")) {
        if (!accept_kw(p, "BRANCH")) return syntax_error(p, "BRANCH");
        st->kind = ST_USE_BRANCH;
        st->branch = arena_alloc(a, sizeof(BranchStmt));
        if (!parse_name(p, &st->branch->name, &st->branch->name_off, "a branch name")) return NULL;
    } else if (accept_kw(p, "DROP")) {
        if (accept_kw(p, "VIEW")) {
            st->kind = ST_DROP_VIEW;
            ViewDef *v = st->view = arena_alloc(a, sizeof(ViewDef));
            if (accept_kw(p, "IF")) {
                if (!accept_kw(p, "EXISTS")) return syntax_error(p, "EXISTS");
                v->if_exists = true;
            }
            QualName q;
            if (!parse_qualified(p, &q, "a view name", false)) return NULL;
            v->name = q.name, v->name_off = q.off, v->schema = q.schema;
            goto done;
        }
        if (accept_kw(p, "TRIGGER")) {
            st->kind = ST_DROP_TRIGGER;
            st->trigger = parse_drop_trigger(p);
            if (!st->trigger) return NULL;
            goto done;
        }
        if (accept_kw(p, "BRANCH")) {
            st->kind = ST_DROP_BRANCH;
            st->branch = arena_alloc(a, sizeof(BranchStmt));
            if (accept_kw(p, "IF")) {
                if (!accept_kw(p, "EXISTS")) return syntax_error(p, "EXISTS");
                st->branch->if_exists = true;
            }
            if (!parse_name(p, &st->branch->name, &st->branch->name_off, "a branch name")) return NULL;
            goto done;
        }
        if (accept_kw(p, "INDEX")) {
            st->kind = ST_DROP_INDEX;
            st->drop_index = arena_alloc(a, sizeof(DropIndex));
            if (accept_kw(p, "IF")) {
                if (!accept_kw(p, "EXISTS")) return syntax_error(p, "EXISTS");
                st->drop_index->if_exists = true;
            }
            QualName q;
            if (!parse_qualified(p, &q, "an index name", false)) return NULL;
            st->drop_index->name = q.name, st->drop_index->name_off = q.off, st->drop_index->schema = q.schema;
            goto done;
        }
        if (!accept_kw(p, "TABLE")) return syntax_error(p, "TABLE");
        st->kind = ST_DROP_TABLE;
        st->drop = parse_drop_table(p);
        if (!st->drop) return NULL;
    } else if (tok_is_kw(&p->tok, "INSERT") || tok_is_kw(&p->tok, "REPLACE")) {
        bool replace = tok_is_kw(&p->tok, "REPLACE");
        advance(p);
        st->kind = ST_INSERT;
        st->insert = parse_insert(p, replace);
        if (!st->insert || !parse_upserts(p, st->insert)) return NULL;
        if (accept_kw(p, "RETURNING") && !parse_result_cols(p, &st->ret, &st->nret)) return NULL;
    } else if (accept_kw(p, "PRAGMA")) {
        st->kind = ST_PRAGMA;
        st->pragma = parse_pragma(p);
        if (!st->pragma) return NULL;
    } else if (tok_is_kw(&p->tok, "ANALYZE") || tok_is_kw(&p->tok, "VACUUM") || tok_is_kw(&p->tok, "REINDEX")) {
        /* ANALYZE [name], VACUUM [schema], REINDEX [name]: nothing to do
         * here (no statistics; the file reuses its pages itself): a pragma
         * that does nothing */
        bool vacuum = tok_is_kw(&p->tok, "VACUUM");
        advance(p);
        st->kind = ST_PRAGMA;
        st->pragma = arena_alloc(p->a, sizeof *st->pragma);
        st->pragma->name = vacuum ? "vacuum" : "analyze";
        const char *n = NULL;
        uint32_t o;
        if (p->tok.kind == TK_IDENT || p->tok.kind == TK_QIDENT) {
            if (!tok_is_kw(&p->tok, "INTO")) {
                if (!parse_name(p, &n, &o, "a name")) return NULL;
                if (accept_op(p, ".") && !parse_name(p, &n, &o, "a name")) return NULL;
            }
        }
        if (vacuum && tok_is_kw(&p->tok, "INTO")) {
            db_error(p->err, "syntax_error", p->tok.off, "VACUUM INTO is not supported");
            db_error_hint(p->err, "copy the database file instead (minidb writes it consistently at every commit)");
            return NULL;
        }
    } else if (accept_kw(p, "UPDATE")) {
        st->kind = ST_UPDATE;
        st->update = parse_update(p);
        if (!st->update) return NULL;
        if (accept_kw(p, "RETURNING") && !parse_result_cols(p, &st->ret, &st->nret)) return NULL;
    } else if (accept_kw(p, "DELETE")) {
        st->kind = ST_DELETE;
        st->del = parse_delete(p);
        if (!st->del) return NULL;
        if (accept_kw(p, "RETURNING") && !parse_result_cols(p, &st->ret, &st->nret)) return NULL;
    } else {
        syntax_error(p, "a statement such as SELECT");
        return NULL;
    }
done:
    return failed(p) ? NULL : st;
}
