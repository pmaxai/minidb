/* Statement parser: which statement it is, PRAGMA, transactions and the
 * other short ones; the files with the long ones are in parse_int.h. */
#include "parser.h"
#include "parse_int.h"
#include "util.h"

#include <string.h>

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
    Parser p = {.a = a, .err = err, .kept = true, .stored = !temp};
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
    if (p.json && p.json_inside == p.njson) p.json->json_own = true; /* (no other call takes JSON) */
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
