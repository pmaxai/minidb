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
           tok_is_kw(t, "CROSS") || tok_is_kw(t, "ON") || tok_is_kw(t, "USING");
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
            if (accept_op(p, ",")) {
                it.join = JOIN_CROSS;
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
        if (tok_is_op(&p->tok, "*")) {
            rc.e = new_expr(p, EX_STAR, start);
            advance(p);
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
            rc.alias = tok_name(p, &p->tok);
            advance(p);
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

/* SELECT, VALUES or WITH … SELECT (nothing consumed yet). */
Select *parse_query(Parser *p) {
    if (accept_kw(p, "SELECT")) return parse_query_after(p, false);
    if (accept_kw(p, "VALUES")) return parse_query_after(p, true);
    if (!accept_kw(p, "WITH")) return syntax_error(p, "SELECT");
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
    Select *s = NULL;
    if (!failed(p)) s = parse_query(p);
    if (s) {
        s->nctes = (int)ctes.len;
        s->ctes = arena_alloc(p->a, sizeof(Cte) * (ctes.len + 1));
        memcpy(s->ctes, ctes.items, sizeof(Cte) * ctes.len);
    }
    vec_free(&ctes);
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

/* Skips column or table constraints up to the next ',' or ')' at depth 0.
 * (Constraints are parsed properly in stage 5.) */
static void skip_constraints(Parser *p) {
    int depth = 0;
    while (p->tok.kind != TK_EOF) {
        if (depth == 0 && (tok_is_op(&p->tok, ",") || tok_is_op(&p->tok, ")"))) return;
        if (tok_is_op(&p->tok, "(")) depth++;
        if (tok_is_op(&p->tok, ")")) depth--;
        advance(p);
    }
}

static bool is_table_constraint(const Token *t) {
    return tok_is_kw(t, "PRIMARY") || tok_is_kw(t, "UNIQUE") || tok_is_kw(t, "CHECK") ||
           tok_is_kw(t, "FOREIGN") || tok_is_kw(t, "CONSTRAINT");
}

static CreateTable *parse_create_table(Parser *p) {
    CreateTable *c = arena_alloc(p->a, sizeof(CreateTable));
    if (accept_kw(p, "IF")) {
        if (!accept_kw(p, "NOT") || !accept_kw(p, "EXISTS")) return syntax_error(p, "IF NOT EXISTS");
        c->if_not_exists = true;
    }
    if (!parse_name(p, &c->name, &c->name_off, "a table name")) return NULL;
    if (!expect_op(p, "(")) return NULL;
    VEC(ColumnDef) cols = {0};
    for (;;) {
        if (is_table_constraint(&p->tok)) {
            skip_constraints(p);
        } else {
            ColumnDef cd = {0};
            uint32_t off;
            if (!parse_name(p, &cd.name, &off, "a column name")) break;
            cd.type = parse_type_name(p);
            skip_constraints(p);
            vec_push(&cols, cd);
        }
        if (!accept_op(p, ",")) break;
    }
    if (!failed(p)) expect_op(p, ")");
    if (failed(p)) {
        vec_free(&cols);
        return NULL;
    }
    c->ncols = (int)cols.len;
    c->cols = arena_alloc(p->a, sizeof(ColumnDef) * (cols.len + 1));
    if (cols.len) memcpy(c->cols, cols.items, sizeof(ColumnDef) * cols.len);
    vec_free(&cols);
    return c;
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

static Insert *parse_insert(Parser *p) {
    Insert *ins = arena_alloc(p->a, sizeof(Insert));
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
    if (tok_is_kw(&p->tok, "SELECT")) {
        ins->select_off = p->tok.off;
        advance(p);
        ins->select = parse_select(p);
        return ins->select ? ins : NULL;
    }
    if (!accept_kw(p, "VALUES")) return syntax_error(p, "VALUES or SELECT");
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
        if (!failed(p) && rows.len && (int)vals.len != ins->row_len) {
            db_error(p->err, "syntax_error", row_off, "all VALUES must have the same number of terms");
        }
        ins->row_len = (int)vals.len;
        Expr **row = arena_alloc(p->a, sizeof(Expr *) * (vals.len + 1));
        if (vals.len) memcpy(row, vals.items, sizeof(Expr *) * vals.len);
        vec_free(&vals);
        if (failed(p)) break;
        vec_push(&rows, row);
        if (!accept_op(p, ",")) break;
    }
    if (failed(p)) {
        vec_free(&rows);
        return NULL;
    }
    ins->nrows = (int)rows.len;
    ins->rows = arena_alloc(p->a, sizeof(Expr **) * (rows.len + 1));
    memcpy(ins->rows, rows.items, sizeof(Expr **) * rows.len);
    vec_free(&rows);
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
    if (tok_is_kw(&p.tok, "SELECT") || tok_is_kw(&p.tok, "VALUES") || tok_is_kw(&p.tok, "WITH")) {
        st->kind = ST_SELECT;
        st->select = parse_query(&p);
        if (!st->select) return NULL;
    } else if (accept_kw(&p, "CREATE")) {
        if (accept_kw(&p, "VECTOR")) {
            if (!accept_kw(&p, "INDEX")) return syntax_error(&p, "INDEX");
            st->kind = ST_CREATE_VECTOR_INDEX;
            st->vindex = parse_vector_index(&p);
            if (!st->vindex) return NULL;
            goto done;
        }
        if (!accept_kw(&p, "TABLE")) return syntax_error(&p, "TABLE");
        st->kind = ST_CREATE_TABLE;
        st->create = parse_create_table(&p);
        if (!st->create) return NULL;
    } else if (accept_kw(&p, "DROP")) {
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
    } else if (accept_kw(&p, "INSERT")) {
        st->kind = ST_INSERT;
        st->insert = parse_insert(&p);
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
