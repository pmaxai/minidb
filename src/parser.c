/* Statement parser: SELECT, CREATE/DROP TABLE, INSERT. */
#include "parser.h"
#include "parse_int.h"
#include "catalog.h"
#include "util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool is_reserved_after_expr(const Token *t) {
    static const char *kws[] = {"FROM", "WHERE", "GROUP", "HAVING", "ORDER", "LIMIT",
                                "UNION", "EXCEPT", "INTERSECT", "OFFSET", "WINDOW", NULL};
    for (int i = 0; kws[i]; i++) {
        if (tok_is_kw(t, kws[i])) return true;
    }
    return false;
}

/* A table or column name (bare or quoted). */
static bool parse_name(Parser *p, const char **name, uint32_t *off, const char *what) {
    if (p->tok.kind != TK_IDENT && p->tok.kind != TK_QIDENT && p->tok.kind != TK_STRING) {
        syntax_error(p, what);
        return false;
    }
    *off = p->tok.off;
    *name = p->tok.kind == TK_STRING ? string_literal(p, &p->tok).u.s : tok_name(p, &p->tok);
    advance(p);
    return true;
}

/* Name list "(a, b, ...)" after USING. */
static bool parse_using(Parser *p, FromItem *it) {
    if (!expect_op(p, "(")) return false;
    VEC(const char *) names = {0};
    VEC(uint32_t) offs = {0};
    for (;;) {
        const char *n;
        uint32_t off;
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

static bool is_join_word(const Token *t) {
    return tok_is_kw(t, "JOIN") || tok_is_kw(t, "LEFT") || tok_is_kw(t, "INNER") ||
           tok_is_kw(t, "CROSS") || tok_is_kw(t, "ON") || tok_is_kw(t, "USING") || tok_is_kw(t, "NATURAL");
}

/* One FROM item: name [(args)] [[AS] alias], or (SELECT …) [[AS] alias]. */
static bool parse_from_item(Parser *p, FromItem *it) {
    if (tok_is_op(&p->tok, "(")) {
        it->off = p->tok.off;
        advance(p);
        it->sub = parse_query(p);
        if (!it->sub || !expect_op(p, ")")) return false;
        it->name = "(subquery)";
    } else if (!parse_name(p, &it->name, &it->off, "a table name")) {
        return false;
    } else if (accept_op(p, "(")) {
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
        if (failed(p)) return false;
    }
    if (accept_kw(p, "AS")) {
        if (p->tok.kind != TK_IDENT && p->tok.kind != TK_QIDENT) {
            syntax_error(p, "an alias");
            return false;
        }
        it->alias = tok_name(p, &p->tok);
        advance(p);
    } else if ((p->tok.kind == TK_IDENT && !is_reserved_after_expr(&p->tok) && !is_join_word(&p->tok)) ||
               p->tok.kind == TK_QIDENT) {
        it->alias = tok_name(p, &p->tok);
        advance(p);
    }
    return true;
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
    s->nfrom = (int)items.len;
    s->from = arena_alloc(p->a, sizeof(FromItem) * (items.len + 1));
    if (items.len) memcpy(s->from, items.items, sizeof(FromItem) * items.len);
    vec_free(&items);
    return !failed(p);
}

/* One SELECT core: result columns through HAVING. */
static Select *parse_core(Parser *p) {
    Select *s = arena_alloc(p->a, sizeof(Select));
    if (accept_kw(p, "DISTINCT")) s->distinct = true;
    else accept_kw(p, "ALL");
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
        uint32_t end = p->prev.off + p->prev.n;
        rc.text = arena_strndup(p->a, p->lx.src + start, end - start);
        if (accept_kw(p, "AS")) {
            if (p->tok.kind != TK_IDENT && p->tok.kind != TK_QIDENT && p->tok.kind != TK_STRING) {
                syntax_error(p, "an alias name");
                break;
            }
            rc.alias = p->tok.kind == TK_STRING ? string_literal(p, &p->tok).u.s : tok_name(p, &p->tok);
            advance(p);
        } else if ((p->tok.kind == TK_IDENT && !is_reserved_after_expr(&p->tok)) ||
                   p->tok.kind == TK_QIDENT) {
            /* `SELECT a FORM t`: an alias that looks like a misspelled FROM
             * and is followed by a name is reported as that typo */
            Token alias = p->tok;
            rc.alias = tok_name(p, &p->tok);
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
        return NULL;
    }
    s->ncols = (int)cols.len;
    s->cols = arena_alloc(p->a, sizeof(ResultCol) * (cols.len + 1));
    memcpy(s->cols, cols.items, sizeof(ResultCol) * cols.len);
    vec_free(&cols);
    if (accept_kw(p, "FROM") && !parse_from(p, s)) return NULL;
    if (accept_kw(p, "WHERE")) {
        s->where = parse_expr(p, 0);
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
            const char *name;
            uint32_t off;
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
        uint32_t off;
        if (!parse_name(p, &c.name, &off, "a table name")) break;
        c.recursive = recursive;
        if (accept_op(p, "(")) {
            VEC(const char *) names = {0};
            for (;;) {
                const char *n;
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
        if (!expect_op(p, "(")) break;
        c.sel = parse_query(p);
        if (!c.sel || !expect_op(p, ")")) break;
        vec_push(&ctes, c);
        if (!accept_op(p, ",")) break;
    }
    *nout = (int)ctes.len;
    *out = arena_alloc(p->a, sizeof(Cte) * (ctes.len + 1));
    if (ctes.len) memcpy(*out, ctes.items, sizeof(Cte) * ctes.len);
    vec_free(&ctes);
    return !failed(p);
}

static Select *parse_query_in(Parser *p);

/* SELECT, VALUES or WITH … SELECT (nothing consumed yet). */
Select *parse_query(Parser *p) {
    if (p->qdepth >= PARSER_MAX_QUERY_DEPTH) {
        db_error(p->err, "too_complex", p->tok.off, "subqueries nested too deeply");
        db_error_hint(p->err, "the limit is %d queries inside each other; split the query", PARSER_MAX_QUERY_DEPTH);
        return NULL;
    }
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
    Select *tail = s;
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
    if (s->next) {
        /* the compound's ORDER BY and LIMIT apply to the combined rows */
        Select *w = arena_alloc(p->a, sizeof(Select));
        w->compound = s;
        s = w;
    }
    if (!parse_order_limit(p, s)) return NULL;
    return s;
}

/* Skips tokens up to the next ',' or ')' at depth 0 (FOREIGN KEY,
 * REFERENCES, GENERATED: accepted but not enforced). */
static void skip_constraints(Parser *p) {
    int depth = 0;
    while (p->tok.kind != TK_EOF) {
        if (depth == 0 && (tok_is_op(&p->tok, ",") || tok_is_op(&p->tok, ")"))) return;
        if (tok_is_op(&p->tok, "(")) depth++;
        if (tok_is_op(&p->tok, ")")) depth--;
        advance(p);
    }
}

/* Source text from offset start to the end of the last consumed token. */
static const char *span_text(Parser *p, uint32_t start) {
    uint32_t end = p->prev.off + p->prev.n;
    return arena_strndup(p->a, p->lx.src + start, end > start ? end - start : 0);
}

/* [ON CONFLICT action]: accepted, the default ABORT is always used. */
static void skip_conflict_clause(Parser *p) {
    if (accept_kw(p, "ON")) {
        if (accept_kw(p, "CONFLICT")) advance(p);
        else syntax_error(p, "CONFLICT");
    }
}

/* CHECK already consumed: "(expr)" → source text of expr (it starts at
 * *at in the statement when at is given). */
static const char *parse_check_at(Parser *p, uint32_t *at) {
    if (!expect_op(p, "(")) return NULL;
    uint32_t start = p->tok.off;
    if (at) *at = start;
    if (!parse_expr(p, 0)) return NULL;
    const char *text = span_text(p, start);
    return expect_op(p, ")") ? text : NULL;
}


/* DEFAULT already consumed: a literal, a signed number, a name or "(expr)". */
static const char *parse_default(Parser *p) {
    uint32_t start = p->tok.off;
    if (accept_op(p, "(")) {
        if (!parse_expr(p, 0) || !expect_op(p, ")")) return NULL;
        return span_text(p, start);
    }
    if (!accept_op(p, "-")) accept_op(p, "+");
    if (p->tok.kind == TK_EOF || tok_is_op(&p->tok, ",") || tok_is_op(&p->tok, ")")) {
        return syntax_error(p, "a default value");
    }
    advance(p);
    return span_text(p, start);
}

/* "(a [COLLATE x] [ASC|DESC], …)" of a table PRIMARY KEY / UNIQUE. */
static bool parse_key_columns(Parser *p, KeyDef *k) {
    if (!expect_op(p, "(")) return false;
    VEC(const char *) names = {0};
    VEC(uint32_t) offs = {0};
    for (;;) {
        const char *n;
        uint32_t off;
        if (!parse_name(p, &n, &off, "a column name")) break;
        if (accept_kw(p, "COLLATE")) advance(p);
        if (!accept_kw(p, "ASC")) accept_kw(p, "DESC");
        vec_push(&names, n);
        vec_push(&offs, off);
        if (!accept_op(p, ",")) break;
    }
    if (!failed(p)) expect_op(p, ")");
    k->n = (int)names.len;
    k->cols = arena_alloc(p->a, sizeof(char *) * (names.len + 1));
    k->offs = arena_alloc(p->a, sizeof(uint32_t) * (names.len + 1));
    if (names.len) {
        memcpy(k->cols, names.items, sizeof(char *) * names.len);
        memcpy(k->offs, offs.items, sizeof(uint32_t) * names.len);
    }
    vec_free(&names);
    vec_free(&offs);
    return !failed(p);
}

typedef VEC(KeyDef) KeyVec;
typedef VEC(const char *) TextVec;
typedef VEC(uint32_t) OffVec;

static KeyDef single_key(Parser *p, const ColumnDef *cd, bool primary) {
    KeyDef k = {.n = 1, .primary = primary};
    k.cols = arena_alloc(p->a, sizeof(char *));
    k.offs = arena_alloc(p->a, sizeof(uint32_t));
    k.cols[0] = cd->name;
    k.offs[0] = cd->off;
    return k;
}

/* Column constraints after the type, up to ',' or ')'. */
static void parse_column_constraints(Parser *p, ColumnDef *cd, KeyVec *keys, TextVec *checks, OffVec *offs) {
    while (!failed(p)) {
        if (accept_kw(p, "CONSTRAINT")) {
            const char *n;
            uint32_t off;
            if (!parse_name(p, &n, &off, "a constraint name")) return;
        } else if (accept_kw(p, "PRIMARY")) {
            if (!accept_kw(p, "KEY")) {
                syntax_error(p, "KEY");
                return;
            }
            if (!accept_kw(p, "ASC")) accept_kw(p, "DESC");
            skip_conflict_clause(p);
            accept_kw(p, "AUTOINCREMENT");
            vec_push(keys, single_key(p, cd, true));
        } else if (accept_kw(p, "NOT")) {
            if (!accept_kw(p, "NULL")) {
                syntax_error(p, "NULL");
                return;
            }
            skip_conflict_clause(p);
            cd->not_null = true;
        } else if (accept_kw(p, "NULL")) {
            skip_conflict_clause(p);
        } else if (accept_kw(p, "UNIQUE")) {
            skip_conflict_clause(p);
            vec_push(keys, single_key(p, cd, false));
        } else if (accept_kw(p, "CHECK")) {
            uint32_t at = 0;
            const char *c = parse_check_at(p, &at);
            if (c) {
                vec_push(checks, c);
                vec_push(offs, at);
            }
        } else if (accept_kw(p, "DEFAULT")) {
            cd->default_sql = parse_default(p);
        } else if (accept_kw(p, "COLLATE")) {
            advance(p);
        } else if (tok_is_kw(&p->tok, "GENERATED") || tok_is_kw(&p->tok, "AS")) {
            cd->gen_off = p->tok.off;
            if (accept_kw(p, "GENERATED") && !accept_kw(p, "ALWAYS")) {
                syntax_error(p, "ALWAYS");
                return;
            }
            if (!accept_kw(p, "AS")) {
                syntax_error(p, "AS");
                return;
            }
            cd->gen_sql = parse_check_at(p, &cd->gen_expr_off);
            cd->gen_stored = accept_kw(p, "STORED");
            if (!cd->gen_stored) accept_kw(p, "VIRTUAL");
        } else if (tok_is_kw(&p->tok, "REFERENCES")) {
            skip_constraints(p);
        } else {
            return;
        }
    }
}

static void parse_table_constraint(Parser *p, KeyVec *keys, TextVec *checks, OffVec *offs) {
    if (accept_kw(p, "CONSTRAINT")) {
        const char *n;
        uint32_t off;
        if (!parse_name(p, &n, &off, "a constraint name")) return;
    }
    KeyDef k = {0};
    if (accept_kw(p, "PRIMARY")) {
        if (!accept_kw(p, "KEY")) {
            syntax_error(p, "KEY");
            return;
        }
        k.primary = true;
        if (parse_key_columns(p, &k)) vec_push(keys, k);
        skip_conflict_clause(p);
    } else if (accept_kw(p, "UNIQUE")) {
        if (parse_key_columns(p, &k)) vec_push(keys, k);
        skip_conflict_clause(p);
    } else if (accept_kw(p, "CHECK")) {
        uint32_t at = 0;
        const char *c = parse_check_at(p, &at);
        if (c) {
            vec_push(checks, c);
            vec_push(offs, at);
        }
    } else {
        skip_constraints(p); /* FOREIGN KEY … */
    }
}

static bool is_table_constraint(const Token *t) {
    return tok_is_kw(t, "PRIMARY") || tok_is_kw(t, "UNIQUE") || tok_is_kw(t, "CHECK") ||
           tok_is_kw(t, "FOREIGN") || tok_is_kw(t, "CONSTRAINT");
}

/* CREATE VIRTUAL TABLE [IF NOT EXISTS] name USING module [(args)]: the
 * module checks its own arguments (fts.c), so they are kept as text. */
static CreateTable *parse_create_virtual(Parser *p) {
    CreateTable *c = arena_alloc(p->a, sizeof(CreateTable));
    if (accept_kw(p, "IF")) {
        if (!accept_kw(p, "NOT") || !accept_kw(p, "EXISTS")) return syntax_error(p, "IF NOT EXISTS");
        c->if_not_exists = true;
    }
    uint32_t start = p->tok.off;
    if (!parse_name(p, &c->name, &c->name_off, "a table name")) return NULL;
    c->vsql_name_len = p->prev.off + p->prev.n - start;
    if (!accept_kw(p, "USING")) return syntax_error(p, "USING");
    if (!parse_name(p, &c->module, &c->module_off, "a module name, e.g. fts5")) return NULL;
    TextVec args = {0};
    VEC(uint32_t) offs = {0};
    if (accept_op(p, "(")) {
        int depth = 0;
        bool have = false;
        uint32_t a0 = 0;
        for (;;) {
            if (p->tok.kind == TK_EOF || p->tok.kind == TK_ERROR) {
                vec_free(&args);
                vec_free(&offs);
                return syntax_error(p, "')'");
            }
            bool end = depth == 0 && (tok_is_op(&p->tok, ",") || tok_is_op(&p->tok, ")"));
            if (end) {
                bool close = tok_is_op(&p->tok, ")");
                if (!have && !(close && args.len == 0)) {
                    vec_free(&args);
                    vec_free(&offs);
                    return syntax_error(p, "a module argument");
                }
                if (have) {
                    vec_push(&args, arena_strndup(p->a, p->lx.src + a0, p->prev.off + p->prev.n - a0));
                    vec_push(&offs, a0);
                }
                have = false;
                advance(p);
                if (close) break;
                continue;
            }
            if (tok_is_op(&p->tok, "(")) depth++;
            if (tok_is_op(&p->tok, ")")) depth--;
            if (!have) a0 = p->tok.off;
            have = true;
            advance(p);
        }
    }
    uint32_t stop = p->prev.off + p->prev.n;
    c->nvargs = (int)args.len;
    c->vargs = arena_alloc(p->a, sizeof(char *) * (args.len + 1));
    c->varg_offs = arena_alloc(p->a, sizeof(uint32_t) * (args.len + 1));
    if (args.len) {
        memcpy(c->vargs, args.items, sizeof(char *) * args.len);
        memcpy(c->varg_offs, offs.items, sizeof(uint32_t) * args.len);
    }
    vec_free(&args);
    vec_free(&offs);
    const char *pre = "CREATE VIRTUAL TABLE ";
    size_t np = strlen(pre), nb = stop - start;
    char *sql = arena_alloc(p->a, np + nb + 1);
    memcpy(sql, pre, np);
    memcpy(sql + np, p->lx.src + start, nb);
    sql[np + nb] = 0;
    c->vsql = sql;
    return c;
}

static CreateTable *parse_create_table(Parser *p) {
    CreateTable *c = arena_alloc(p->a, sizeof(CreateTable));
    if (accept_kw(p, "IF")) {
        if (!accept_kw(p, "NOT") || !accept_kw(p, "EXISTS")) return syntax_error(p, "IF NOT EXISTS");
        c->if_not_exists = true;
    }
    if (!parse_name(p, &c->name, &c->name_off, "a table name")) return NULL;
    if (accept_kw(p, "AS")) {
        if (!tok_is_kw(&p->tok, "SELECT") && !tok_is_kw(&p->tok, "VALUES") && !tok_is_kw(&p->tok, "WITH")) {
            return syntax_error(p, "SELECT, VALUES or WITH after AS");
        }
        c->as_query = parse_query(p);
        return c->as_query ? c : NULL;
    }
    if (!expect_op(p, "(")) return NULL;
    VEC(ColumnDef) cols = {0};
    KeyVec keys = {0};
    TextVec checks = {0};
    OffVec check_offs = {0};
    for (;;) {
        if (is_table_constraint(&p->tok)) {
            parse_table_constraint(p, &keys, &checks, &check_offs);
        } else {
            ColumnDef cd = {0};
            if (!parse_name(p, &cd.name, &cd.off, "a column name")) break;
            cd.type = parse_type_name(p);
            parse_column_constraints(p, &cd, &keys, &checks, &check_offs);
            vec_push(&cols, cd);
        }
        if (failed(p) || !accept_op(p, ",")) break;
    }
    if (!failed(p)) expect_op(p, ")");
    if (!failed(p)) {
        c->ncols = (int)cols.len;
        c->cols = arena_alloc(p->a, sizeof(ColumnDef) * (cols.len + 1));
        if (cols.len) memcpy(c->cols, cols.items, sizeof(ColumnDef) * cols.len);
        c->nkeys = (int)keys.len;
        c->keys = arena_alloc(p->a, sizeof(KeyDef) * (keys.len + 1));
        if (keys.len) memcpy(c->keys, keys.items, sizeof(KeyDef) * keys.len);
        c->nchecks = (int)checks.len;
        c->checks = arena_alloc(p->a, sizeof(char *) * (checks.len + 1));
        if (checks.len) memcpy(c->checks, checks.items, sizeof(char *) * checks.len);
        c->check_offs = arena_alloc(p->a, sizeof(uint32_t) * (checks.len + 1));
        if (check_offs.len) memcpy(c->check_offs, check_offs.items, sizeof(uint32_t) * check_offs.len);
    }
    vec_free(&cols);
    vec_free(&keys);
    vec_free(&checks);
    vec_free(&check_offs);
    return failed(p) ? NULL : c;
}

static DropTable *parse_drop_table(Parser *p) {
    DropTable *d = arena_alloc(p->a, sizeof(DropTable));
    if (accept_kw(p, "IF")) {
        if (!accept_kw(p, "EXISTS")) return syntax_error(p, "EXISTS");
        d->if_exists = true;
    }
    if (!parse_name(p, &d->name, &d->name_off, "a table name")) return NULL;
    return d;
}

static Update *parse_update(Parser *p) {
    Update *u = arena_alloc(p->a, sizeof(Update));
    if (accept_kw(p, "OR")) {
        if (accept_kw(p, "IGNORE")) u->conflict = OC_IGNORE;
        else if (accept_kw(p, "REPLACE")) u->conflict = OC_REPLACE;
        else if (accept_kw(p, "FAIL")) u->conflict = OC_FAIL;
        else if (accept_kw(p, "ROLLBACK")) u->conflict = OC_ROLLBACK;
        else if (!accept_kw(p, "ABORT")) {
            return syntax_error(p, "IGNORE, REPLACE, ABORT, FAIL or ROLLBACK");
        }
    }
    if (!parse_name(p, &u->table, &u->table_off, "a table name")) return NULL;
    if (!accept_kw(p, "SET")) return syntax_error(p, "SET");
    VEC(const char *) cols = {0};
    VEC(uint32_t) offs = {0};
    VEC(Expr *) exprs = {0};
    for (;;) {
        const char *n;
        uint32_t off;
        if (!parse_name(p, &n, &off, "a column name")) break;
        if (!expect_op(p, "=")) break;
        Expr *e = parse_expr(p, 0);
        if (!e) break;
        vec_push(&cols, n);
        vec_push(&offs, off);
        vec_push(&exprs, e);
        if (!accept_op(p, ",")) break;
    }
    u->n = (int)cols.len;
    u->cols = arena_alloc(p->a, sizeof(char *) * (cols.len + 1));
    u->col_offs = arena_alloc(p->a, sizeof(uint32_t) * (cols.len + 1));
    u->exprs = arena_alloc(p->a, sizeof(Expr *) * (cols.len + 1));
    if (cols.len) {
        memcpy(u->cols, cols.items, sizeof(char *) * cols.len);
        memcpy(u->col_offs, offs.items, sizeof(uint32_t) * cols.len);
        memcpy(u->exprs, exprs.items, sizeof(Expr *) * cols.len);
    }
    vec_free(&cols);
    vec_free(&offs);
    vec_free(&exprs);
    if (failed(p)) return NULL;
    if (accept_kw(p, "WHERE")) {
        u->where = parse_expr(p, 0);
        if (!u->where) return NULL;
    }
    return u;
}

static Delete *parse_delete(Parser *p) {
    Delete *d = arena_alloc(p->a, sizeof(Delete));
    if (!accept_kw(p, "FROM")) return syntax_error(p, "FROM");
    if (!parse_name(p, &d->table, &d->table_off, "a table name")) return NULL;
    if (accept_kw(p, "WHERE")) {
        d->where = parse_expr(p, 0);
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
        if (accept_kw(p, "IGNORE")) ins->conflict = OC_IGNORE;
        else if (accept_kw(p, "REPLACE")) ins->conflict = OC_REPLACE;
        else if (accept_kw(p, "FAIL")) ins->conflict = OC_FAIL;
        else if (accept_kw(p, "ROLLBACK")) ins->conflict = OC_ROLLBACK;
        else if (!accept_kw(p, "ABORT")) {
            return syntax_error(p, "IGNORE, REPLACE, ABORT, FAIL or ROLLBACK");
        }
    }
    if (!accept_kw(p, "INTO")) return syntax_error(p, "INTO");
    if (!parse_name(p, &ins->table, &ins->table_off, "a table name")) return NULL;
    if (accept_op(p, "(")) {
        VEC(const char *) names = {0};
        VEC(uint32_t) offs = {0};
        for (;;) {
            const char *n;
            uint32_t off;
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

/* CREATE VECTOR INDEX name ON t (col) METRIC m [USING method] [WITH (k = v, ...)] */
static VecIndexDef *parse_vector_index(Parser *p) {
    VecIndexDef *d = arena_alloc(p->a, sizeof(VecIndexDef));
    if (!parse_name(p, &d->name, &d->name_off, "an index name")) return NULL;
    if (!accept_kw(p, "ON")) return syntax_error(p, "ON");
    if (!parse_name(p, &d->table, &d->table_off, "a table name")) return NULL;
    if (!expect_op(p, "(")) return NULL;
    if (!parse_name(p, &d->column, &d->column_off, "a column name")) return NULL;
    if (!expect_op(p, ")")) return NULL;
    if (!accept_kw(p, "METRIC")) return syntax_error(p, "METRIC");
    if (!parse_name(p, &d->metric, &d->metric_off, "a metric (cosine or l2)")) return NULL;
    if (accept_kw(p, "USING")) {
        if (!parse_name(p, &d->method, &d->method_off, "a method name")) return NULL;
    }
    if (accept_kw(p, "WITH")) {
        /* options are accepted here and interpreted by the method */
        if (!expect_op(p, "(")) return NULL;
        int depth = 1;
        while (depth > 0 && p->tok.kind != TK_EOF) {
            if (tok_is_op(&p->tok, "(")) depth++;
            if (tok_is_op(&p->tok, ")")) depth--;
            advance(p);
        }
        if (depth) return syntax_error(p, "')'");
    }
    return d;
}

/* After ALTER TABLE. */
static AlterTable *parse_alter(Parser *p) {
    AlterTable *al = arena_alloc(p->a, sizeof(AlterTable));
    if (!parse_name(p, &al->table, &al->table_off, "a table name")) return NULL;
    if (accept_kw(p, "RENAME")) {
        al->rename = true;
        if (accept_kw(p, "TO")) {
            return parse_name(p, &al->new_name, &al->new_name_off, "a table name") ? al : NULL;
        }
        accept_kw(p, "COLUMN");
        if (!parse_name(p, &al->column, &al->column_off, "a column name")) return NULL;
        if (!accept_kw(p, "TO")) return syntax_error(p, "TO");
        return parse_name(p, &al->new_name, &al->new_name_off, "a column name") ? al : NULL;
    }
    if (accept_kw(p, "DROP")) {
        accept_kw(p, "COLUMN");
        al->drop_column = true;
        return parse_name(p, &al->column, &al->column_off, "a column name") ? al : NULL;
    }
    if (!accept_kw(p, "ADD")) return syntax_error(p, "ADD, RENAME or DROP");
    accept_kw(p, "COLUMN");
    CreateTable *c = arena_alloc(p->a, sizeof(CreateTable));
    c->name = al->table;
    c->name_off = al->table_off;
    ColumnDef *cd = arena_alloc(p->a, sizeof(ColumnDef));
    if (!parse_name(p, &cd->name, &cd->off, "a column name")) return NULL;
    cd->type = parse_type_name(p);
    KeyVec keys = {0};
    TextVec checks = {0};
    OffVec check_offs = {0};
    parse_column_constraints(p, cd, &keys, &checks, &check_offs);
    c->cols = cd;
    c->ncols = 1;
    c->nkeys = (int)keys.len;
    c->nchecks = (int)checks.len;
    c->checks = arena_alloc(p->a, sizeof(char *) * (checks.len + 1));
    if (checks.len) memcpy(c->checks, checks.items, sizeof(char *) * checks.len);
    c->check_offs = arena_alloc(p->a, sizeof(uint32_t) * (checks.len + 1));
    if (check_offs.len) memcpy(c->check_offs, check_offs.items, sizeof(uint32_t) * check_offs.len);
    vec_free(&keys);
    vec_free(&checks);
    vec_free(&check_offs);
    al->add = c;
    return failed(p) ? NULL : al;
}

/* After CREATE [UNIQUE] INDEX. */
static IndexDef *parse_index(Parser *p, bool unique) {
    IndexDef *d = arena_alloc(p->a, sizeof(IndexDef));
    d->unique = unique;
    if (accept_kw(p, "IF")) {
        if (!accept_kw(p, "NOT") || !accept_kw(p, "EXISTS")) return syntax_error(p, "IF NOT EXISTS");
        d->if_not_exists = true;
    }
    if (!parse_name(p, &d->name, &d->name_off, "an index name")) return NULL;
    if (!accept_kw(p, "ON")) return syntax_error(p, "ON");
    if (!parse_name(p, &d->table, &d->table_off, "a table name")) return NULL;
    d->key.primary = false;
    return parse_key_columns(p, &d->key) ? d : NULL;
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

Stmt *parse_statement(Arena *a, const char *src, size_t len, DbError *err) {
    Parser p = {0};
    p.a = a;
    p.err = err;
    lexer_init(&p.lx, src, len);
    advance(&p);
    while (accept_op(&p, ";")) {}
    if (p.tok.kind == TK_EOF) return NULL;
    Stmt *st = arena_alloc(a, sizeof(Stmt));
    st->off = p.tok.off;
    if (accept_kw(&p, "EXPLAIN")) {
        st->explain = true;
        if (accept_kw(&p, "QUERY") && !accept_kw(&p, "PLAN")) return syntax_error(&p, "PLAN");
    }
    if (accept_kw(&p, "WITH")) {
        /* WITH … in front of INSERT, UPDATE or DELETE: the CTEs belong to
         * the statement; in front of a query, to the query. */
        if (!parse_with_list(&p, &st->ctes, &st->nctes)) return NULL;
        if (tok_is_kw(&p.tok, "SELECT") || tok_is_kw(&p.tok, "VALUES") || tok_is_kw(&p.tok, "WITH")) {
            st->kind = ST_SELECT;
            st->select = parse_query(&p);
            if (!st->select) return NULL;
            if (!st->select->nctes) {
                st->select->ctes = st->ctes;
                st->select->nctes = st->nctes;
                st->nctes = 0;
            }
            goto done;
        }
        if (!tok_is_kw(&p.tok, "INSERT") && !tok_is_kw(&p.tok, "REPLACE") && !tok_is_kw(&p.tok, "UPDATE") &&
            !tok_is_kw(&p.tok, "DELETE")) {
            return syntax_error(&p, "SELECT, INSERT, UPDATE or DELETE");
        }
    }
    if (tok_is_kw(&p.tok, "SELECT") || tok_is_kw(&p.tok, "VALUES") || tok_is_kw(&p.tok, "WITH")) {
        st->kind = ST_SELECT;
        st->select = parse_query(&p);
        if (!st->select) return NULL;
    } else if (accept_kw(&p, "CREATE")) {
        if (accept_kw(&p, "BRANCH")) {
            st->kind = ST_CREATE_BRANCH;
            st->branch = arena_alloc(a, sizeof(BranchStmt));
            if (!parse_name(&p, &st->branch->name, &st->branch->name_off, "a branch name")) return NULL;
            if (accept_kw(&p, "FROM") &&
                !parse_name(&p, &st->branch->from, &st->branch->from_off, "a branch name")) {
                return NULL;
            }
            goto done;
        }
        if (accept_kw(&p, "VECTOR")) {
            if (!accept_kw(&p, "INDEX")) return syntax_error(&p, "INDEX");
            st->kind = ST_CREATE_VECTOR_INDEX;
            st->vindex = parse_vector_index(&p);
            if (!st->vindex) return NULL;
            goto done;
        }
        if (accept_kw(&p, "VIRTUAL")) {
            if (!accept_kw(&p, "TABLE")) return syntax_error(&p, "TABLE");
            st->kind = ST_CREATE_TABLE;
            st->create = parse_create_virtual(&p);
            if (!st->create) return NULL;
            goto done;
        }
        bool unique = accept_kw(&p, "UNIQUE");
        if (accept_kw(&p, "INDEX")) {
            st->kind = ST_CREATE_INDEX;
            st->index = parse_index(&p, unique);
            if (!st->index) return NULL;
            goto done;
        }
        if (unique) return syntax_error(&p, "INDEX");
        if (!accept_kw(&p, "TABLE")) return syntax_error(&p, "TABLE or INDEX");
        st->kind = ST_CREATE_TABLE;
        st->create = parse_create_table(&p);
        if (!st->create) return NULL;
    } else if (accept_kw(&p, "BEGIN")) {
        st->kind = ST_BEGIN;
        if (!accept_kw(&p, "DEFERRED") && !accept_kw(&p, "IMMEDIATE")) accept_kw(&p, "EXCLUSIVE");
        accept_kw(&p, "TRANSACTION");
    } else if (accept_kw(&p, "COMMIT") || accept_kw(&p, "END")) {
        st->kind = ST_COMMIT;
        accept_kw(&p, "TRANSACTION");
    } else if (accept_kw(&p, "ROLLBACK")) {
        st->kind = ST_ROLLBACK;
        accept_kw(&p, "TRANSACTION");
    } else if (accept_kw(&p, "ALTER")) {
        if (!accept_kw(&p, "TABLE")) return syntax_error(&p, "TABLE");
        st->kind = ST_ALTER_TABLE;
        st->alter = parse_alter(&p);
        if (!st->alter) return NULL;
    } else if (accept_kw(&p, "USE")) {
        if (!accept_kw(&p, "BRANCH")) return syntax_error(&p, "BRANCH");
        st->kind = ST_USE_BRANCH;
        st->branch = arena_alloc(a, sizeof(BranchStmt));
        if (!parse_name(&p, &st->branch->name, &st->branch->name_off, "a branch name")) return NULL;
    } else if (accept_kw(&p, "DROP")) {
        if (accept_kw(&p, "BRANCH")) {
            st->kind = ST_DROP_BRANCH;
            st->branch = arena_alloc(a, sizeof(BranchStmt));
            if (accept_kw(&p, "IF")) {
                if (!accept_kw(&p, "EXISTS")) return syntax_error(&p, "EXISTS");
                st->branch->if_exists = true;
            }
            if (!parse_name(&p, &st->branch->name, &st->branch->name_off, "a branch name")) return NULL;
            goto done;
        }
        if (accept_kw(&p, "INDEX")) {
            st->kind = ST_DROP_INDEX;
            st->drop_index = arena_alloc(a, sizeof(DropIndex));
            if (accept_kw(&p, "IF")) {
                if (!accept_kw(&p, "EXISTS")) return syntax_error(&p, "EXISTS");
                st->drop_index->if_exists = true;
            }
            if (!parse_name(&p, &st->drop_index->name, &st->drop_index->name_off, "an index name")) {
                return NULL;
            }
            goto done;
        }
        if (!accept_kw(&p, "TABLE")) return syntax_error(&p, "TABLE");
        st->kind = ST_DROP_TABLE;
        st->drop = parse_drop_table(&p);
        if (!st->drop) return NULL;
    } else if (tok_is_kw(&p.tok, "INSERT") || tok_is_kw(&p.tok, "REPLACE")) {
        bool replace = tok_is_kw(&p.tok, "REPLACE");
        advance(&p);
        st->kind = ST_INSERT;
        st->insert = parse_insert(&p, replace);
        if (!st->insert) return NULL;
    } else if (accept_kw(&p, "UPDATE")) {
        st->kind = ST_UPDATE;
        st->update = parse_update(&p);
        if (!st->update) return NULL;
    } else if (accept_kw(&p, "DELETE")) {
        st->kind = ST_DELETE;
        st->del = parse_delete(&p);
        if (!st->del) return NULL;
    } else {
        syntax_error(&p, "a statement such as SELECT");
        return NULL;
    }
done:
    while (accept_op(&p, ";")) {}
    if (p.tok.kind != TK_EOF) {
        syntax_error(&p, "end of statement");
        return NULL;
    }
    return st;
}
