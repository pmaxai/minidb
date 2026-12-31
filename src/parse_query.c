/* Queries: SELECT, VALUES, WITH, compounds, and what stands in FROM; names
 * of tables and columns. */
#include "parse_int.h"
#include "parser.h"
#include "util.h"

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

/* Is the keyword at p->tok meant as a table's name, rather than what follows
 * one that is missing (SELECT * FROM WHERE id = 1)? */
static bool meant_as_name(const Parser *p) {
    static const char *const likely[] = {"ORDER", "GROUP", "INDEX", "TABLE", "TRANSACTION", "CHECK", "DEFAULT", "REFERENCES", "UNIQUE", "PRIMARY", "CASE", "COMMIT", NULL};
    int at = 0;
    while (likely[at] && !tok_is_kw(&p->tok, likely[at])) at++;
    if (at > 1) return likely[at] != NULL;
    DbError scratch = {0};
    Parser next = *p;
    next.err = &scratch;
    advance(&next);
    return !tok_is_kw(&next.tok, "BY");
}

/* A table or column name (bare or quoted). */
/* read: the name is only looked up, so a keyword is taken, too: "no such
 * table: order" with the tables there are says more than "near order". */
static bool parse_any_name(Parser *p, const char **name, uint32_t *off, const char *what, bool read) {
    if (!is_name(&p->tok) && p->tok.kind != TK_STRING && !(read && p->tok.kind == TK_IDENT && meant_as_name(p))) return name_error(p, what);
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
void count_reads(const Parser *p) {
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
bool parse_indexed(Parser *p, const char **name, uint32_t *off) {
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
bool parse_changed_alias(Parser *p, const char **alias) {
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
bool parse_from(Parser *p, Select *s) {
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
                if (it.natural) syntax_error(p, "JOIN");
                break;
            }
        }
        if (!parse_from_item(p, &it)) break;
        if (items.len && accept_kw(p, "ON")) {
            it.on = row_implied_terms(p, parse_expr(p, 0));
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
static Select *parse_core_rest(Parser *p, Select *s);

static Select *parse_core(Parser *p) {
    Select *s = arena_alloc(p->a, sizeof(Select));
    s->off = p->prev.off;
    s->kept = p->kept;
    if (accept_kw(p, "DISTINCT")) s->distinct = true;
    else accept_kw(p, "ALL");
    if (!parse_result_cols(p, &s->cols, &s->ncols)) return NULL;
    return parse_core_rest(p, s);
}

/* Result columns (SELECT's list, RETURNING): expr [AS alias] | * | t.* */
bool parse_result_cols(Parser *p, ResultCol **out, int *nout) {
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
            if (rc.e->kind == EX_STAR && ((p->tok.kind == TK_IDENT && !is_reserved_after_expr(&p->tok)) || p->tok.kind == TK_QIDENT || p->tok.kind == TK_STRING)) { /* (t.*) */
                syntax_error(p, "FROM");
                break;
            }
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
    s->kept = p->kept;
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
bool parse_with_list(Parser *p, Cte **out, int *nout) {
    accept_kw(p, "RECURSIVE"); /* (allowed; any of them may be recursive) */
    VEC(Cte) ctes = {0};
    for (;;) {
        Cte c = {0};
        uint32_t off = 0;
        if (!parse_name(p, &c.name, &off, "a table name")) break;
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
        for (; s; s = s->next) s->core = true;
        s = w;
    }
    if (!parse_order_limit(p, s)) return NULL;
    return s;
}
