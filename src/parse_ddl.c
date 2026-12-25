/* Statement parser, schema statements: CREATE TABLE (columns,
 * constraints, generated columns), CREATE VIRTUAL TABLE … USING fts5,
 * DROP TABLE, CREATE [UNIQUE] INDEX, CREATE VECTOR INDEX, ALTER TABLE. */
#include "parser.h"
#include "parse_int.h"
#include "catalog.h"
#include "strbuf.h"
#include "util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Source text from offset start to the end of the last consumed token. */
static const char *span_text(Parser *p, uint32_t start) {
    uint32_t end = p->prev.off + p->prev.n;
    return arena_strndup(p->a, p->lx.src + start, end > start ? end - start : 0);
}

/* [ON CONFLICT action] of a constraint. */
static OnConflict conflict_clause(Parser *p) {
    if (!accept_kw(p, "ON")) return OC_NONE;
    if (accept_kw(p, "CONFLICT")) return parse_conflict_action(p);
    syntax_error(p, "CONFLICT");
    return OC_NONE;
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
    /* a bare name is text: DEFAULT hello */
    if (p->tok.kind == TK_QIDENT || (p->tok.kind == TK_IDENT && !tok_is_kw(&p->tok, "TRUE") && !tok_is_kw(&p->tok, "FALSE") &&
                                     !tok_is_kw(&p->tok, "NULL") && !tok_is_kw(&p->tok, "CURRENT_DATE") &&
                                     !tok_is_kw(&p->tok, "CURRENT_TIME") && !tok_is_kw(&p->tok, "CURRENT_TIMESTAMP"))) {
        if (is_reserved_word(&p->tok) || is_join_word(&p->tok)) return syntax_error(p, "a default value");
        StrBuf q;
        sb_init(&q);
        sb_putc(&q, '\'');
        for (const char *s = tok_name(p, &p->tok); *s; s++) {
            if (*s == '\'') sb_putc(&q, '\'');
            sb_putc(&q, *s);
        }
        sb_putc(&q, '\'');
        const char *text = arena_strndup(p->a, q.buf, q.len);
        sb_free(&q);
        advance(p);
        return text;
    }
    if (!accept_op(p, "-")) accept_op(p, "+");
    if (p->tok.kind == TK_EOF || tok_is_op(&p->tok, ",") || tok_is_op(&p->tok, ")")) {
        return syntax_error(p, "a default value");
    }
    advance(p);
    return span_text(p, start);
}

/* The collation name after COLLATE (advanced past); -1 with the error
 * set when it is missing or unknown. */
static int parse_collation(Parser *p) {
    bool name = p->tok.kind == TK_IDENT || p->tok.kind == TK_QIDENT || p->tok.kind == TK_STRING;
    int c = name ? collation_find(tok_name(p, &p->tok), strlen(tok_name(p, &p->tok))) : -1;
    if (c < 0) {
        if (!name) {
            syntax_error(p, "a collation: BINARY, NOCASE or RTRIM");
            return -1;
        }
        db_error(p->err, "syntax_error", p->tok.off, "no such collation sequence: %s", tok_name(p, &p->tok));
        db_error_hint(p->err, "collations: BINARY, NOCASE, RTRIM");
        return -1;
    }
    advance(p);
    return c;
}

/* "(a [COLLATE x] [ASC|DESC], …)" of a table PRIMARY KEY / UNIQUE. */
static bool parse_key_columns(Parser *p, KeyDef *k) {
    if (!expect_op(p, "(")) return false;
    VEC(const char *) names = {0};
    VEC(uint32_t) offs = {0};
    VEC(int) colls = {0};
    VEC(bool) descs = {0};
    bool any_coll = false, any_desc = false;
    for (;;) {
        const char *n = NULL;
        uint32_t off = 0;
        if (!parse_name(p, &n, &off, "a column name")) break;
        int coll = -1;
        if (accept_kw(p, "COLLATE")) {
            if ((coll = parse_collation(p)) < 0) break;
            any_coll = true;
        }
        const bool desc = !accept_kw(p, "ASC") && accept_kw(p, "DESC");
        any_desc |= desc;
        vec_push(&descs, desc);
        vec_push(&names, n);
        vec_push(&offs, off);
        vec_push(&colls, coll);
        if (!accept_op(p, ",")) break;
    }
    if (!failed(p)) expect_op(p, ")");
    k->n = (int)names.len;
    k->cols = arena_alloc(p->a, sizeof(char *) * (names.len + 1));
    k->offs = arena_alloc(p->a, sizeof(uint32_t) * (names.len + 1));
    k->colls = NULL;
    if (names.len) {
        memcpy(k->cols, names.items, sizeof(char *) * names.len);
        memcpy(k->offs, offs.items, sizeof(uint32_t) * names.len);
    }
    if (any_coll && names.len) {
        k->colls = arena_alloc(p->a, sizeof(int) * (names.len + 1));
        memcpy(k->colls, colls.items, sizeof(int) * names.len);
    }
    if (any_desc && names.len) {
        k->descs = arena_alloc(p->a, sizeof(bool) * (names.len + 1));
        memcpy(k->descs, descs.items, sizeof(bool) * names.len);
    }
    vec_free(&names);
    vec_free(&offs);
    vec_free(&colls);
    vec_free(&descs);
    return !failed(p);
}

typedef VEC(const char *) TextVec;

/* What a CREATE TABLE has besides its columns. */
typedef struct Parts {
    VEC(KeyDef) keys;
    TextVec checks;
    VEC(uint32_t) offs; /* where each CHECK starts */
    VEC(int) at;        /* the column it was written at; -1: none */
    VEC(FkDef) fks;
    VEC(ConsSpan) spans;
    int col;            /* the column being read; -1: none any more */
} Parts;

/* … into c; frees the vectors. */
static void take_parts(Parser *p, CreateTable *c, Parts *x) {
    c->nkeys = (int)x->keys.len;
    c->keys = arena_alloc(p->a, sizeof(KeyDef) * (x->keys.len + 1));
    if (x->keys.len) memcpy(c->keys, x->keys.items, sizeof(KeyDef) * x->keys.len);
    c->nchecks = (int)x->checks.len;
    c->checks = arena_alloc(p->a, sizeof(char *) * (x->checks.len + 1));
    if (x->checks.len) memcpy(c->checks, x->checks.items, sizeof(char *) * x->checks.len);
    c->check_offs = arena_alloc(p->a, sizeof(uint32_t) * (x->offs.len + 1));
    if (x->offs.len) memcpy(c->check_offs, x->offs.items, sizeof(uint32_t) * x->offs.len);
    c->check_cols = arena_alloc(p->a, sizeof(int) * (x->checks.len + 1));
    if (x->at.len) memcpy(c->check_cols, x->at.items, sizeof(int) * x->at.len);
    c->nfks = (int)x->fks.len;
    c->fks = arena_alloc(p->a, sizeof(FkDef) * (x->fks.len + 1));
    if (x->fks.len) memcpy(c->fks, x->fks.items, sizeof(FkDef) * x->fks.len);
    c->nspans = (int)x->spans.len;
    c->spans = arena_alloc(p->a, sizeof(ConsSpan) * (x->spans.len + 1));
    if (x->spans.len) memcpy(c->spans, x->spans.items, sizeof(ConsSpan) * x->spans.len);
    vec_free(&x->spans);
    vec_free(&x->keys);
    vec_free(&x->checks);
    vec_free(&x->offs);
    vec_free(&x->at);
    vec_free(&x->fks);
}

/* CHECK already consumed. */
static void add_check(Parser *p, Parts *x) {
    uint32_t at = 0;
    const char *c = parse_check_at(p, &at);
    if (!c) return;
    vec_push(&x->checks, c);
    vec_push(&x->offs, at);
}

static KeyDef single_key(Parser *p, const ColumnDef *cd, bool primary) {
    KeyDef k = {.n = 1, .primary = primary};
    k.cols = arena_alloc(p->a, sizeof(char *));
    k.offs = arena_alloc(p->a, sizeof(uint32_t));
    k.cols[0] = cd->name;
    k.offs[0] = cd->off;
    return k;
}

static bool not_deferrable(Parser *p) {
    if (!tok_is_kw(&p->tok, "NOT")) return false;
    const Parser save = *p;
    advance(p);
    const bool yes = tok_is_kw(&p->tok, "DEFERRABLE");
    *p = save;
    return yes;
}

/* [[NOT] DEFERRABLE [INITIALLY DEFERRED | IMMEDIATE]]: true if the check
 * waits for COMMIT. */
static bool parse_deferrable(Parser *p) {
    const bool no = accept_kw(p, "NOT");
    if (!accept_kw(p, "DEFERRABLE")) {
        if (no) syntax_error(p, "DEFERRABLE");
        return false;
    }
    if (!accept_kw(p, "INITIALLY")) return false;
    if (accept_kw(p, "DEFERRED")) return !no;
    if (!accept_kw(p, "IMMEDIATE")) syntax_error(p, "DEFERRED or IMMEDIATE");
    return false;
}

/* "(a, b)" of a foreign key. */
static bool fk_columns(Parser *p, const char ***names, uint32_t **offs, int *n) {
    KeyDef k = {0};
    if (!parse_key_columns(p, &k)) return false;
    *names = k.cols, *offs = k.offs, *n = k.n;
    return true;
}

/* REFERENCES already consumed: parent [(cols)] [ON DELETE | UPDATE action]
 * [MATCH name] …; f->cols are there. */
static bool parse_references(Parser *p, FkDef *f) {
    if (!parse_name(p, &f->parent, &f->parent_off, "a table name")) return false;
    if (tok_is_op(&p->tok, "(") && !fk_columns(p, &f->to, &f->to_offs, &f->nto)) return false;
    while (!failed(p)) {
        const char *skipped;
        uint32_t off = 0;
        if (accept_kw(p, "MATCH")) { /* (says nothing, as in SQLite) */
            if (!parse_name(p, &skipped, &off, "SIMPLE, PARTIAL or FULL")) return false;
            continue;
        }
        if (!accept_kw(p, "ON")) break;
        unsigned char none, *to = accept_kw(p, "DELETE") ? &f->on_delete : accept_kw(p, "UPDATE") ? &f->on_update : accept_kw(p, "INSERT") ? &none : NULL;
        if (!to) {
            syntax_error(p, "DELETE or UPDATE");
        } else if (accept_kw(p, "CASCADE")) {
            *to = FK_CASCADE;
        } else if (accept_kw(p, "RESTRICT")) {
            *to = FK_RESTRICT;
        } else if (accept_kw(p, "SET")) {
            if (accept_kw(p, "NULL")) *to = FK_SET_NULL;
            else if (accept_kw(p, "DEFAULT")) *to = FK_SET_DEFAULT;
            else syntax_error(p, "NULL or DEFAULT");
        } else if (accept_kw(p, "NO")) {
            if (accept_kw(p, "ACTION")) *to = FK_NO_ACTION;
            else syntax_error(p, "ACTION");
        } else {
            syntax_error(p, "CASCADE, SET NULL, SET DEFAULT, RESTRICT or NO ACTION");
        }
    }
    return !failed(p);
}

/* A constraint that starts at `from` ends with the last token. */
static void add_span(Parser *p, Parts *x, uint32_t from, const char *name, ConsKind kind) {
    vec_push(&x->spans, ((ConsSpan){from, p->prev.off + p->prev.n, name, x->col, kind}));
}

/* CONSTRAINT name, if it is there. */
static bool constraint_name(Parser *p, const char **name) {
    uint32_t off = 0;
    return !accept_kw(p, "CONSTRAINT") || parse_name(p, name, &off, "a constraint name");
}

/* DEFAULT, COLLATE and AS (…): what a column has that is no constraint
 * (a CONSTRAINT name before it is a constraint of its own). */
static bool parse_column_property(Parser *p, ColumnDef *cd) {
    if (accept_kw(p, "DEFAULT")) {
        cd->default_sql = parse_default(p);
    } else if (accept_kw(p, "COLLATE")) {
        const int c = parse_collation(p);
        if (c >= 0) cd->coll = c;
    } else if (tok_is_kw(&p->tok, "GENERATED") || tok_is_kw(&p->tok, "AS")) {
        cd->gen_off = p->tok.off;
        if (accept_kw(p, "GENERATED") && !accept_kw(p, "ALWAYS")) return syntax_error(p, "ALWAYS");
        if (!accept_kw(p, "AS")) return syntax_error(p, "AS");
        cd->gen_sql = parse_check_at(p, &cd->gen_expr_off);
        cd->gen_stored = accept_kw(p, "STORED");
        if (!cd->gen_stored) accept_kw(p, "VIRTUAL");
    } else {
        return false;
    }
    return true;
}

/* The constraint at the current token into cd and x; false: there is none. */
static bool parse_column_constraint(Parser *p, ColumnDef *cd, Parts *x, ConsKind *kind) {
    if (accept_kw(p, "PRIMARY")) {
        if (!accept_kw(p, "KEY")) return syntax_error(p, "KEY");
        KeyDef k = single_key(p, cd, true);
        if (!accept_kw(p, "ASC")) k.desc = accept_kw(p, "DESC");
        if (k.desc) *(k.descs = arena_alloc(p->a, sizeof *k.descs)) = true;
        k.conflict = (unsigned char)conflict_clause(p);
        if (accept_kw(p, "AUTOINCREMENT")) cd->autoinc = true;
        vec_push(&x->keys, k);
        *kind = CK_KEY;
    } else if (accept_kw(p, "NOT")) {
        if (!accept_kw(p, "NULL")) return syntax_error(p, "NULL");
        cd->nn_conflict = (unsigned char)conflict_clause(p);
        cd->not_null = true;
        *kind = CK_NOT_NULL;
    } else if (accept_kw(p, "NULL")) {
        conflict_clause(p); /* (says nothing) */
        *kind = CK_NULL;
    } else if (accept_kw(p, "UNIQUE")) {
        KeyDef k = single_key(p, cd, false);
        k.conflict = (unsigned char)conflict_clause(p);
        vec_push(&x->keys, k);
        *kind = CK_KEY;
    } else if (accept_kw(p, "CHECK")) {
        add_check(p, x);
        *kind = CK_CHECK;
    } else if (accept_kw(p, "REFERENCES")) {
        FkDef f = {.n = 1, .of_column = true};
        const KeyDef k = single_key(p, cd, false);
        f.cols = k.cols, f.offs = k.offs;
        if (parse_references(p, &f)) vec_push(&x->fks, f);
        *kind = CK_REFERENCES;
    } else {
        return false;
    }
    return !failed(p);
}

/* Column constraints after the type, up to ',' or ')'. */
static void parse_column_constraints(Parser *p, ColumnDef *cd, Parts *x) {
    const size_t fk0 = x->fks.len;
    while (!failed(p)) {
        const uint32_t from = p->tok.off;
        const char *name = NULL;
        ConsKind kind = CK_NAME;
        if (tok_is_kw(&p->tok, "DEFERRABLE") || not_deferrable(p)) { /* (belongs to the REFERENCES before) */
            const bool late = parse_deferrable(p);
            if (x->fks.len > fk0) x->fks.items[x->fks.len - 1].deferred = late;
            if (x->spans.len) x->spans.items[x->spans.len - 1].to = p->prev.off + p->prev.n;
        } else if (!constraint_name(p, &name)) {
            return;
        } else if (parse_column_constraint(p, cd, x, &kind) || name) {
            add_span(p, x, from, name, kind);
        } else if (!parse_column_property(p, cd)) {
            break;
        }
    }
    cd->end = p->tok.off;
}

static void parse_table_constraint(Parser *p, Parts *x) {
    const uint32_t from = p->tok.off;
    const char *name = NULL;
    ConsKind kind = CK_KEY;
    KeyDef k = {0};
    if (!constraint_name(p, &name)) return;
    if (accept_kw(p, "PRIMARY")) {
        if (!accept_kw(p, "KEY")) {
            syntax_error(p, "KEY");
            return;
        }
        k.primary = true;
        if (!parse_key_columns(p, &k)) return;
        k.conflict = (unsigned char)conflict_clause(p);
        vec_push(&x->keys, k);
    } else if (accept_kw(p, "UNIQUE")) {
        if (!parse_key_columns(p, &k)) return;
        k.conflict = (unsigned char)conflict_clause(p);
        vec_push(&x->keys, k);
    } else if (accept_kw(p, "CHECK")) {
        add_check(p, x);
        conflict_clause(p); /* (a CHECK takes one, which says nothing, as in SQLite) */
        kind = CK_CHECK;
    } else if (accept_kw(p, "FOREIGN")) {
        FkDef f = {0};
        if (!accept_kw(p, "KEY")) {
            syntax_error(p, "KEY");
            return;
        }
        if (!fk_columns(p, &f.cols, &f.offs, &f.n)) return;
        if (!accept_kw(p, "REFERENCES")) {
            syntax_error(p, "REFERENCES");
            return;
        }
        if (!parse_references(p, &f)) return;
        f.deferred = parse_deferrable(p);
        vec_push(&x->fks, f);
        kind = CK_REFERENCES;
    } else if (tok_is_op(&p->tok, ",") || tok_is_op(&p->tok, ")") || tok_is_kw(&p->tok, "CONSTRAINT")) {
        kind = CK_NAME; /* (says nothing) */
    } else {
        syntax_error(p, "PRIMARY KEY, UNIQUE, CHECK or FOREIGN KEY");
    }
    add_span(p, x, from, name, kind);
}

static bool is_table_constraint(const Token *t) {
    return tok_is_kw(t, "PRIMARY") || tok_is_kw(t, "UNIQUE") || tok_is_kw(t, "CHECK") ||
           tok_is_kw(t, "FOREIGN") || tok_is_kw(t, "CONSTRAINT");
}

/* CREATE VIRTUAL TABLE [IF NOT EXISTS] name USING module [(args)]: the
 * module checks its own arguments (fts.c), so they are kept as text. */
CreateTable *parse_create_virtual(Parser *p) {
    CreateTable *c = arena_alloc(p->a, sizeof(CreateTable));
    if (accept_kw(p, "IF")) {
        if (!accept_kw(p, "NOT") || !accept_kw(p, "EXISTS")) return syntax_error(p, "IF NOT EXISTS");
        c->if_not_exists = true;
    }
    QualName q;
    if (!parse_qualified(p, &q, "a table name", true)) return NULL;
    c->name = q.name, c->name_off = q.off, c->schema = q.schema, c->temp = q.schema == 't';
    uint32_t start = q.off; /* (the kept text leaves "main." out, as SQLite) */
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

CreateTable *parse_create_table(Parser *p) {
    CreateTable *c = arena_alloc(p->a, sizeof(CreateTable));
    if (accept_kw(p, "IF")) {
        if (!accept_kw(p, "NOT") || !accept_kw(p, "EXISTS")) return syntax_error(p, "IF NOT EXISTS");
        c->if_not_exists = true;
    }
    QualName q;
    if (!parse_qualified(p, &q, "a table name", true)) return NULL;
    c->name = q.name, c->name_off = q.off, c->schema = q.schema, c->temp = q.schema == 't';
    if (accept_kw(p, "AS")) {
        if (!tok_is_kw(&p->tok, "SELECT") && !tok_is_kw(&p->tok, "VALUES") && !tok_is_kw(&p->tok, "WITH")) {
            return syntax_error(p, "SELECT, VALUES or WITH after AS");
        }
        c->as_query = parse_query(p);
        return c->as_query ? c : NULL;
    }
    if (!expect_op(p, "(")) return NULL;
    VEC(ColumnDef) cols = {0};
    Parts x = {0};
    uint32_t comma = 0;
    for (bool constraints = false;;) {
        if (is_table_constraint(&p->tok) && cols.len) {
            if (!constraints) c->cons_at = comma, x.col = -1;
            constraints = true;
            while (!failed(p) && is_table_constraint(&p->tok)) parse_table_constraint(p, &x); /* (commas between them may be left out) */
        } else if (constraints) {
            syntax_error(p, "a table constraint (columns come first)");
        } else {
            ColumnDef cd = {0};
            if (!parse_name(p, &cd.name, &cd.off, "a column name")) break;
            cd.type = parse_type_name(p);
            parse_column_constraints(p, &cd, &x);
            vec_push(&cols, cd);
            x.col++;
        }
        while (x.at.len < x.checks.len) vec_push(&x.at, constraints ? -1 : (int)cols.len - 1);
        comma = p->tok.off;
        if (failed(p) || !accept_op(p, ",")) break;
    }
    c->close_at = p->tok.off;
    if (!c->cons_at) c->cons_at = c->close_at;
    if (!failed(p)) expect_op(p, ")");
    c->end = c->close_at + 1;
    while (!failed(p) && (tok_is_kw(&p->tok, "STRICT") || tok_is_kw(&p->tok, "WITHOUT"))) { /* table options */
        if (accept_kw(p, "STRICT")) {
            c->strict = true;
        } else {
            uint32_t at = p->tok.off;
            advance(p);
            if (!tok_is_kw(&p->tok, "ROWID")) {
                syntax_error(p, "ROWID");
                break;
            }
            advance(p);
            c->norowid = at + 1;
        }
        c->end = p->tok.off; /* (as SQLite: up to the ';') */
        if (!accept_op(p, ",")) break;
    }
    if (!failed(p)) {
        c->ncols = (int)cols.len;
        c->cols = arena_alloc(p->a, sizeof(ColumnDef) * (cols.len + 1));
        if (cols.len) memcpy(c->cols, cols.items, sizeof(ColumnDef) * cols.len);
    }
    vec_free(&cols);
    take_parts(p, c, &x);
    return failed(p) ? NULL : c;
}

DropTable *parse_drop_table(Parser *p) {
    DropTable *d = arena_alloc(p->a, sizeof(DropTable));
    if (accept_kw(p, "IF")) {
        if (!accept_kw(p, "EXISTS")) return syntax_error(p, "EXISTS");
        d->if_exists = true;
    }
    QualName q;
    if (!parse_qualified(p, &q, "a table name", false)) return NULL;
    d->name = q.name, d->name_off = q.off, d->schema = q.schema;
    return d;
}

/* CREATE VECTOR INDEX name ON t (col) METRIC m [USING method] [WITH (k = v, ...)] */
VecIndexDef *parse_vector_index(Parser *p) {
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

/* Where what ALTER TABLE adds ends: SQLite takes comments after it, too
 * (but one up to the line's end would hide what comes after it). */
static uint32_t added_end(Parser *p) {
    const uint32_t last = p->prev.off + p->prev.n;
    uint32_t end = p->tok.off;
    while (end > last && strchr(" \t\r\n\f", p->lx.src[end - 1])) end--;
    for (uint32_t i = last; i + 1 < end; i++) {
        if (p->lx.src[i] == '-' && p->lx.src[i + 1] == '-') return last;
    }
    return end;
}

/* ALTER [COLUMN] c SET NOT NULL [ON CONFLICT …], … DROP NOT NULL. */
static AlterTable *alter_not_null(Parser *p, AlterTable *al) {
    accept_kw(p, "COLUMN");
    if (!parse_name(p, &al->column, &al->column_off, "a column name")) return NULL;
    const bool set = accept_kw(p, "SET");
    if (!set && !accept_kw(p, "DROP")) syntax_error(p, "SET NOT NULL or DROP NOT NULL");
    al->cons = set ? AC_SET_NOT_NULL : AC_DROP_NOT_NULL;
    al->from = p->tok.off;
    if (!failed(p) && (!accept_kw(p, "NOT") || !accept_kw(p, "NULL"))) syntax_error(p, "NOT NULL");
    if (failed(p)) {
        db_error_hint(p->err, "expected SET NOT NULL or DROP NOT NULL; other changes of a column: CREATE TABLE new (…), INSERT INTO new SELECT … FROM %s, DROP TABLE %s, "
                              "ALTER TABLE new RENAME TO %s", al->table, al->table, al->table);
        return NULL;
    }
    if (set) conflict_clause(p);
    al->to = added_end(p);
    return failed(p) ? NULL : al;
}

/* After ADD: [CONSTRAINT name] CHECK (expr) [ON CONFLICT …]. */
static AlterTable *alter_add_check(Parser *p, AlterTable *al) {
    al->cons = AC_ADD_CHECK;
    al->from = p->tok.off;
    if (accept_kw(p, "CONSTRAINT") && !parse_name(p, &al->cons_name, &al->cons_off, "a constraint name")) return NULL;
    if (!accept_kw(p, "CHECK")) {
        const bool unique = tok_is_kw(&p->tok, "UNIQUE"), foreign = tok_is_kw(&p->tok, "FOREIGN");
        syntax_error(p, "CHECK (…)");
        if (unique) db_error_hint(p->err, "a table that is there gets a UNIQUE key by CREATE UNIQUE INDEX name ON %s (…)", al->table);
        else db_error_hint(p->err, "ALTER TABLE adds CHECKs and columns%s; for other constraints: CREATE TABLE new (…), INSERT INTO new SELECT … FROM %s, DROP TABLE %s, "
                                   "ALTER TABLE new RENAME TO %s", foreign ? " (also with REFERENCES)" : "", al->table, al->table, al->table);
        return NULL;
    }
    al->check = parse_check_at(p, &al->check_off);
    conflict_clause(p);
    al->to = added_end(p);
    return failed(p) ? NULL : al;
}

/* After ALTER TABLE. */
AlterTable *parse_alter(Parser *p) {
    AlterTable *al = arena_alloc(p->a, sizeof(AlterTable));
    QualName q;
    if (!parse_qualified(p, &q, "a table name", false)) return NULL;
    al->table = q.name, al->table_off = q.off, al->schema = q.schema;
    if (accept_kw(p, "RENAME")) {
        al->rename = true;
        if (accept_kw(p, "TO")) {
            al->new_quoted = true; /* (tables' new names always, as SQLite) */
            return parse_name(p, &al->new_name, &al->new_name_off, "a table name") ? al : NULL;
        }
        accept_kw(p, "COLUMN");
        if (!parse_name(p, &al->column, &al->column_off, "a column name")) return NULL;
        if (!accept_kw(p, "TO")) return syntax_error(p, "TO");
        al->new_quoted = p->tok.kind != TK_IDENT;
        return parse_name(p, &al->new_name, &al->new_name_off, "a column name") ? al : NULL;
    }
    if (accept_kw(p, "ALTER")) return alter_not_null(p, al);
    if (accept_kw(p, "DROP")) {
        if (accept_kw(p, "CONSTRAINT")) {
            al->cons = AC_DROP;
            return parse_name(p, &al->cons_name, &al->cons_off, "a constraint name") ? al : NULL;
        }
        accept_kw(p, "COLUMN");
        al->drop_column = true;
        return parse_name(p, &al->column, &al->column_off, "a column name") ? al : NULL;
    }
    if (!accept_kw(p, "ADD")) return syntax_error(p, "ADD, RENAME, DROP or ALTER");
    if (is_table_constraint(&p->tok)) return alter_add_check(p, al);
    accept_kw(p, "COLUMN");
    CreateTable *c = arena_alloc(p->a, sizeof(CreateTable));
    c->name = al->table;
    c->name_off = al->table_off;
    ColumnDef *cd = arena_alloc(p->a, sizeof(ColumnDef));
    al->from = p->tok.off;
    if (!parse_name(p, &cd->name, &cd->off, "a column name")) return NULL;
    cd->type = parse_type_name(p);
    Parts x = {0};
    parse_column_constraints(p, cd, &x);
    c->cols = cd;
    c->ncols = 1;
    take_parts(p, c, &x);
    al->add = c;
    al->to = added_end(p);
    return failed(p) ? NULL : al;
}

/* After CREATE [UNIQUE] INDEX (the statement starts at start): plain
 * columns [COLLATE c] [ASC|DESC] fill d->key; an expression among them
 * or a WHERE makes it complex (all items in d->exprs, the text kept). */
IndexDef *parse_index(Parser *p, bool unique, uint32_t start) {
    IndexDef *d = arena_alloc(p->a, sizeof(IndexDef));
    d->unique = unique;
    if (accept_kw(p, "IF")) {
        if (!accept_kw(p, "NOT") || !accept_kw(p, "EXISTS")) return syntax_error(p, "IF NOT EXISTS");
        d->if_not_exists = true;
    }
    QualName q;
    if (!parse_qualified(p, &q, "an index name", true)) return NULL;
    d->name = q.name, d->name_off = q.off, d->schema = q.schema;
    if (!accept_kw(p, "ON")) return syntax_error(p, "ON");
    if (!parse_name(p, &d->table, &d->table_off, "a table name")) return NULL;
    d->key.primary = false;
    if (!expect_op(p, "(")) return NULL;
    VEC(Expr *) items = {0};
    VEC(bool) desc = {0};
    for (;;) {
        Expr *e = parse_expr(p, 0);
        if (!e) break;
        vec_push(&items, e);
        bool dsc = !accept_kw(p, "ASC") && accept_kw(p, "DESC");
        vec_push(&desc, dsc);
        if (!accept_op(p, ",")) break;
    }
    if (!failed(p)) expect_op(p, ")");
    if (!failed(p) && accept_kw(p, "WHERE")) d->where = parse_expr(p, 0);
    if (failed(p)) {
        vec_free(&items);
        vec_free(&desc);
        return NULL;
    }
    int n = (int)items.len;
    d->exprs = arena_alloc(p->a, sizeof(Expr *) * (size_t)(n + 1));
    memcpy(d->exprs, items.items, sizeof(Expr *) * (size_t)n);
    d->desc = arena_alloc(p->a, sizeof(bool) * (size_t)(n + 1));
    memcpy(d->desc, desc.items, sizeof(bool) * (size_t)n);
    d->nexprs = n;
    vec_free(&items);
    vec_free(&desc);
    d->complex = d->where != NULL;
    d->key.n = n;
    d->key.cols = arena_alloc(p->a, sizeof(char *) * (size_t)(n + 1));
    d->key.offs = arena_alloc(p->a, sizeof(uint32_t) * (size_t)(n + 1));
    for (int i = 0; i < n; i++) {
        const Expr *e = d->exprs[i], *c = e->kind == EX_COLLATE ? e->a : e;
        if (c->kind != EX_COLUMN || c->table) {
            d->complex = true;
            continue;
        }
        d->key.cols[i] = c->name;
        d->key.offs[i] = c->off;
        if (e != c) {
            if (!d->key.colls) {
                d->key.colls = arena_alloc(p->a, sizeof(int) * (size_t)(n + 1));
                for (int j = 0; j < n; j++) d->key.colls[j] = -1;
            }
            d->key.colls[i] = e->coll;
        }
    }
    /* (as SQLite stores it: its own CREATE [UNIQUE] INDEX, then the text
     * from the name on, without IF NOT EXISTS) */
    (void)start;
    size_t end = p->tok.kind == TK_EOF || tok_is_op(&p->tok, ";") ? p->tok.off : p->prev.off + p->prev.n; /* (up to the ';') */
    const char *head = unique ? "CREATE UNIQUE INDEX " : "CREATE INDEX ";
    size_t hn = strlen(head), tn = end - d->name_off;
    char *sql = arena_alloc_raw(p->a, hn + tn + 1);
    memcpy(sql, head, hn);
    memcpy(sql + hn, p->lx.src + d->name_off, tn);
    sql[hn + tn] = 0;
    d->sql = sql;
    return d;
}

