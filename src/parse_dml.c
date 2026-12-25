/* INSERT, UPDATE and DELETE with their conflict clauses and RETURNING. */
#include "parse_int.h"
#include "util.h"

#include <string.h>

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

Update *parse_update(Parser *p) {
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

Delete *parse_delete(Parser *p) {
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
Insert *parse_insert(Parser *p, bool replace) {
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
bool parse_upserts(Parser *p, Insert *ins) {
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
