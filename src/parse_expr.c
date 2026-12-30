/* Expression parser (Pratt, SQLite precedence) and shared helpers. */
#include "ast_copy.h"
#include "parse_int.h"
#include "parser.h"
#include "util.h"

#include <string.h>

static bool is_query_start(const Token *t) {
    return tok_is_kw(t, "SELECT") || tok_is_kw(t, "VALUES") || tok_is_kw(t, "WITH");
}

static Expr *parse_special(Parser *p, Expr *left, bool neg);

/* (first, x, …) after its first value: a row value (EX_ROW). */
static Expr *parse_row(Parser *p, Expr *first, uint32_t off) {
    VEC(Expr *) xs = {0};
    vec_push(&xs, first);
    while (accept_op(p, ",")) {
        Expr *x = parse_expr(p, 0);
        if (!x) break;
        vec_push(&xs, x);
    }
    for (size_t i = 0; i < xs.len && !failed(p); i++) {
        if (xs.items[i]->kind == EX_ROW) row_misused(p, xs.items[i]->off); /* (no rows inside rows) */
    }
    if (!failed(p)) expect_op(p, ")");
    if (failed(p)) {
        vec_free(&xs);
        return NULL;
    }
    Expr *r = new_expr(p, EX_ROW, off);
    r->nargs = (int)xs.len;
    r->args = arena_alloc(p->a, sizeof(Expr *) * xs.len);
    memcpy(r->args, xs.items, sizeof(Expr *) * xs.len);
    vec_free(&xs);
    r->end = p->prev.off + p->prev.n;
    return r;
}

void *row_misused(Parser *p, uint32_t off) {
    db_error(p->err, "syntax_error", off, "row value misused");
    db_error_hint(p->err, "a row value (a, b) can be compared with another of the same size or a subquery, "
                          "tested with IN (SELECT …), or assigned with UPDATE … SET (a, b) = …");
    return NULL;
}

/* A subquery's number of columns as written (0: known only when it runs,
 * SELECT *). */
static int select_width(const Select *s) {
    while (s && s->compound) s = s->compound;
    if (!s) return 0;
    if (s->nvalues) return s->values_len;
    for (int i = 0; i < s->ncols; i++) {
        if (s->cols[i].e->kind == EX_STAR) return 0;
    }
    return s->ncols;
}

/* x's size as a row value: an EX_ROW's, a subquery's with 2+ columns
 * written out; 0 for a scalar (or a SELECT * subquery). */
static int row_width(const Expr *x) {
    if (!x) return 0;
    if (x->kind == EX_ROW) return x->nargs;
    if (x->kind == EX_SUBQUERY) {
        int w = select_width(x->sub);
        return w >= 2 ? w : 0;
    }
    return 0;
}

/* The operands xs (NULLs skipped) compared with each other: as row values
 * if any is one (row_width), all of the same size then (subqueries get it
 * as the number of columns they must have). The size, 0 for scalars, -1
 * after an error. */
int row_operands(Parser *p, Expr *const *xs, int n, uint32_t off) {
    int size = 0;
    for (int i = 0; i < n && !size; i++) {
        if (xs[i] && xs[i]->kind == EX_ROW) size = xs[i]->nargs;
    }
    for (int i = 0; i < n && !size; i++) size = row_width(xs[i]);
    for (int i = 0; size && i < n; i++) {
        if (!xs[i]) continue;
        if (xs[i]->kind == EX_SUBQUERY) xs[i]->rown = size;
        else if (xs[i]->kind != EX_ROW || xs[i]->nargs != size) {
            row_misused(p, off);
            return -1;
        }
    }
    return size;
}

static Expr *parse_primary(Parser *p) {
    Token t = p->tok;
    Expr *e;
    switch (t.kind) {
    case TK_PARAM: return parse_param(p);
    case TK_INTEGER:
    case TK_FLOAT:
        e = new_expr(p, EX_LITERAL, t.off);
        t = no_separators(p, t);
        if (t.kind == TK_FLOAT) {
            e->lit = float_literal(&t);
        } else if (!integer_literal(&t, &e->lit)) {
            db_error(p->err, "syntax_error", t.off, "hex literal too big: %.*s", (int)t.n, t.p);
            return NULL;
        } else {
            e->pow63 = is_two_pow63(&t);
            e->hexmin = t.n > 2 && t.p[0] == '0' && (t.p[1] == 'x' || t.p[1] == 'X') && e->lit.type == VT_INT &&
                        e->lit.u.i == INT64_MIN;
        }
        advance(p);
        return e;
    case TK_STRING:
        e = new_expr(p, EX_LITERAL, t.off);
        e->lit = string_literal(p, &t);
        advance(p);
        return e;
    case TK_BLOB:
        e = new_expr(p, EX_LITERAL, t.off);
        if (!blob_literal(p, &t, &e->lit)) {
            db_error(p->err, "syntax_error", t.off, "malformed blob literal: %.*s", (int)t.n, t.p);
            return NULL;
        }
        advance(p);
        return e;
    case TK_IDENT:
        if (tok_is_kw(&t, "EXISTS")) {
            advance(p);
            if (!expect_op(p, "(")) return NULL;
            if (!is_query_start(&p->tok)) return syntax_error(p, "SELECT");
            e = new_expr(p, EX_EXISTS, t.off);
            e->sub = parse_query(p);
            if (!e->sub || !expect_op(p, ")")) return NULL;
            return e;
        }
        if (tok_is_kw(&t, "NULL") || tok_is_kw(&t, "TRUE") || tok_is_kw(&t, "FALSE")) {
            e = new_expr(p, EX_LITERAL, t.off);
            if (tok_is_kw(&t, "TRUE")) e->lit = v_int(1), e->truefalse = true;
            else if (tok_is_kw(&t, "FALSE")) e->lit = v_int(0), e->truefalse = true;
            else e->lit = v_null();
            advance(p);
            return e;
        }
        if (tok_is_kw(&t, "CURRENT_DATE") || tok_is_kw(&t, "CURRENT_TIME") || tok_is_kw(&t, "CURRENT_TIMESTAMP")) {
            e = new_expr(p, EX_FUNC, t.off); /* date(), time(), datetime(): now */
            e->clock = true;
            e->name = t.n == 12 && (t.p[8] | 0x20) == 'd' ? "date" : t.n == 12 ? "time" : "datetime";
            advance(p);
            e->end = p->prev.off + p->prev.n;
            return e;
        }
        if (tok_is_kw(&t, "CASE")) return parse_case(p);
        if (tok_is_kw(&t, "CAST")) return parse_cast(p);
        if (is_reserved_word(&t)) break; /* "expected an expression, found 'AND'" */
        /* fall through */
    case TK_QIDENT: {
        advance(p);
        if (tok_is_op(&p->tok, "(") && t.kind == TK_IDENT) {
            p->prev = t;
            return parse_function(p, &t);
        }
        e = new_expr(p, EX_COLUMN, t.off);
        e->name = tok_name(p, &t);
        if (accept_op(p, ".")) {
            if (tok_is_op(&p->tok, "*")) { /* t.* (only valid as a result column) */
                e->kind = EX_STAR;
                e->table = e->name;
                advance(p);
                return e;
            }
            if (!is_name(&p->tok)) return name_error(p, "a column name");
            e->table = e->name;
            e->name = tok_name(p, &p->tok);
            advance(p);
            if (accept_op(p, ".")) { /* schema.table.column: the schema as in FROM (main/temp) */
                if (!is_name(&p->tok)) return name_error(p, "a column name");
                const char *sch = e->table;
                size_t n = strlen(sch);
                e->table = e->name;
                e->name = tok_name(p, &p->tok);
                advance(p);
                if (!(n == 4 && (ascii_casecmp_n(sch, 4, "main", 4) == 0 || ascii_casecmp_n(sch, 4, "temp", 4) == 0))) {
                    size_t m = strlen(e->table); /* another schema: a table name nothing has */
                    char *full = arena_alloc(p->a, n + m + 2);
                    memcpy(full, sch, n);
                    full[n] = '.';
                    memcpy(full + n + 1, e->table, m + 1);
                    e->table = full;
                }
            }
        }
        return e;
    }
    case TK_OP:
        if (tok_is_op(&t, "(")) {
            advance(p);
            if (is_query_start(&p->tok)) {
                e = new_expr(p, EX_SUBQUERY, t.off);
                e->sub = parse_query(p);
                if (!e->sub || !expect_op(p, ")")) return NULL;
                e->sub->one_row = true;
                return e;
            }
            e = parse_expr(p, 0);
            if (e && tok_is_op(&p->tok, ",")) return parse_row(p, e, t.off);
            if (!e || !expect_op(p, ")")) return NULL;
            return e;
        }
        break;
    default: break;
    }
    if (p->tok.kind == TK_IDENT) { /* (SELECT order FROM t, WHERE order = 1: meant as a name) */
        Lexer ahead = p->lx;
        const Token next = lexer_next(&ahead);
        if (tok_is_kw(&next, "FROM") || (next.kind == TK_OP && !tok_is_op(&next, "(") && !tok_is_op(&next, "*") && !tok_is_op(&next, "-") && !tok_is_op(&next, "+"))) return name_error(p, "an expression");
    }
    return syntax_error(p, "an expression");
}

typedef struct BinOp {
    const char *text;
    uint32_t n;      /* strlen(text): the table is scanned after every operand */
    bool kw;
    OpKind op;
    int prec;
} BinOp;

#define BINOP(t, kw, op, prec) {t, sizeof t - 1, kw, op, prec}
static const BinOp binops[] = {
    BINOP("OR", true, OP_OR, 1),      BINOP("AND", true, OP_AND, 2),
    BINOP("=", false, OP_EQ, 4),      BINOP("==", false, OP_EQ, 4),
    BINOP("!=", false, OP_NE, 4),     BINOP("<>", false, OP_NE, 4),
    BINOP("<", false, OP_LT, 5),      BINOP("<=", false, OP_LE, 5),
    BINOP(">", false, OP_GT, 5),      BINOP(">=", false, OP_GE, 5),
    BINOP("&", false, OP_BITAND, 6),  BINOP("|", false, OP_BITOR, 6),
    BINOP("<<", false, OP_SHL, 6),    BINOP(">>", false, OP_SHR, 6),
    BINOP("+", false, OP_ADD, 7),     BINOP("-", false, OP_SUB, 7),
    BINOP("*", false, OP_MUL, 8),     BINOP("/", false, OP_DIV, 8),
    BINOP("%", false, OP_MOD, 8),     BINOP("||", false, OP_CONCAT, 9),
    BINOP("->", false, OP_PTR, 9),    BINOP("->>", false, OP_PTR2, 9),
};
#undef BINOP

#define PREC_NOT 3
#define PREC_EQ 4
#define PREC_UNARY 11

/* A literal other than NULL (also with a sign), as written. */
static bool some_literal(const Expr *e) {
    while (e->kind == EX_UNARY && (e->op == OP_NEG || e->op == OP_POS)) e = e->a;
    return e->kind == EX_LITERAL && !e->bound && !e->truefalse && e->lit.type != VT_NULL;
}

/* An integer literal 0 as written (not FALSE, 0.0 or '0'), or `5 IS NULL`, which is that for SQLite. */
static bool int_zero(const Parser *p, const Expr *e) {
    if (e->kind == EX_BINARY && e->op == OP_IS && e->b->kind == EX_LITERAL && !e->b->bound && e->b->lit.type == VT_NULL) return some_literal(e->a);
    return e->kind == EX_LITERAL && e->lit.type == VT_INT && e->lit.u.i == 0 &&
           (e->folded || (e->off < p->lx.len && p->lx.src[e->off] >= '0' && p->lx.src[e->off] <= '9'));
}

/* A function is called in e (not in a subquery of it). */
static bool calls(const Expr *e) {
    if (!e) return false;
    if (e->kind == EX_FUNC || e->kind == EX_LIKE || e->kind == EX_MATCH || (e->kind == EX_BINARY && (e->op == OP_PTR || e->op == OP_PTR2))) return true;
    if (calls(e->a) || calls(e->b) || calls(e->c)) return true;
    for (int i = 0; i < e->nargs; i++) {
        if (calls(e->args[i])) return true;
    }
    return false;
}

static Expr *make_binary(Parser *p, OpKind op, Expr *l, Expr *r) {
    if (op == OP_AND && (int_zero(p, l) || int_zero(p, r)) && !calls(l) && !calls(r)) {
        /* SQLite folds `x AND 0` to 0 while parsing (sqlite3ExprAnd), so
         * names in x are never resolved: no error for them (unless a
         * function is called there: since some version after 3.45) */
        Expr *z = new_expr(p, EX_LITERAL, l->off);
        z->lit = v_int(0);
        z->folded = z->bound = true; /* (and it is not the number of a column in GROUP BY or ORDER BY) */ /* (and it is not the number of a column in GROUP BY or ORDER BY: SQLite 3.55) */
        z->end = r->end;
        return fin(p, z);
    }
    bool cmp = op >= OP_EQ && op <= OP_GE; /* (IS and IS NOT included) */
    Expr *e = new_expr(p, EX_BINARY, l->off);
    if (cmp && (row_width(l) || row_width(r))) {
        Expr *xs[2] = {l, r};
        int n = row_operands(p, xs, 2, l->off);
        if (n < 0) return NULL;
        if (l->kind == EX_ROW && r->kind == EX_ROW && (op == OP_EQ || op == OP_NE || op == OP_IS || op == OP_ISNOT)) {
            /* (a, b) = (x, y) is exactly a = x AND b = y (<>: a <> x OR b <> y),
             * NULLs included: plain terms that joins and indexes can use */
            Expr *t = NULL;
            for (int i = 0; i < n; i++) {
                Expr *pair = make_binary(p, op, l->args[i], r->args[i]);
                if (!pair) return NULL;
                t = t ? make_binary(p, op == OP_EQ || op == OP_IS ? OP_AND : OP_OR, t, pair) : pair;
                if (!t) return NULL;
            }
            t->off = l->off;
            t->end = r->end;
            return t;
        }
        e->kind = EX_ROWCMP;
        e->rown = n;
    }
    e->op = op;
    e->a = l;
    e->b = r;
    e->end = r->end;
    return fin(p, e);
}

static Expr *parse_prefix_in(Parser *p);

static Expr *parse_prefix(Parser *p) {
    return fin(p, parse_prefix_in(p));
}

static Expr *parse_prefix_in(Parser *p) {
    Token t = p->tok;
    OpKind op = OP_NONE;
    int prec = PREC_UNARY;
    if (tok_is_kw(&t, "NOT")) {
        op = OP_NOT;
        prec = PREC_NOT;
    } else if (tok_is_op(&t, "-")) {
        op = OP_NEG;
    } else if (tok_is_op(&t, "+")) {
        op = OP_POS;
    } else if (tok_is_op(&t, "~")) {
        op = OP_BITNOT;
    }
    if (op == OP_NONE) {
        Expr *e = parse_primary(p);
        if (e && !e->end) e->end = p->prev.off + p->prev.n;
        return e;
    }
    advance(p);
    Expr *a = parse_expr(p, prec);
    if (!a) return NULL;
    /* -9223372036854775808 is the smallest integer, not a real (exactly
     * those digits: ...809 rounds to the same double but stays a real) */
    if (op == OP_NEG && a->kind == EX_LITERAL && a->hexmin) {
        db_error(p->err, "syntax_error", t.off, "hex literal too big: -0x8000000000000000");
        db_error_hint(p->err, "-0x8000000000000000 has no integer value; write -9223372036854775808");
        return NULL;
    }
    if (op == OP_NEG && a->kind == EX_LITERAL && a->pow63) {
        a->pow63 = false;
        a->lit = v_int(INT64_MIN);
        a->off = t.off;
        return a;
    }
    Expr *e = new_expr(p, EX_UNARY, t.off);
    e->op = op;
    e->a = a;
    e->end = a->end;
    return e;
}

static bool has_call(const Expr *e) {
    if (!e) return false;
    if (e->kind == EX_FUNC || has_call(e->a) || has_call(e->b) || has_call(e->c)) return true;
    for (int i = 0; i < e->nargs; i++) {
        if (has_call(e->args[i])) return true;
    }
    return false;
}

/* e, (a, b) IN ((1, 2), (3, 4), …) with many rows of literals, as IN (VALUES
 * (1, 2), …), which SQLite makes of all: the rows are hashed once. */
static void rows_as_values(Parser *p, Expr *e) {
    if (e->nargs < 16) return;
    for (int i = 0; i < e->nargs; i++) {
        const Expr *r = e->args[i];
        if (r->kind != EX_ROW) return;
        for (int j = 0; j < r->nargs; j++) {
            if (r->args[j]->kind != EX_LITERAL) return;
        }
    }
    Select *s = arena_alloc(p->a, sizeof *s);
    s->off = e->args[0]->off;
    s->nvalues = e->nargs;
    s->values_len = e->args[0]->nargs;
    s->values = arena_alloc(p->a, sizeof *s->values * (size_t)(e->nargs + 1));
    for (int i = 0; i < e->nargs; i++) s->values[i] = e->args[i]->args;
    e->sub = s;
    e->nargs = 0;
    e->args = NULL;
}

/* x [NOT] IN (): no (yes), whatever x is. As in SQLite x is not computed; a
 * function in it still has to be one. */
static Expr *in_nothing(Parser *p, Expr *x, bool neg) {
    Expr *e = new_expr(p, EX_LITERAL, x->off);
    e->lit = v_int(neg);
    e->end = p->prev.off + p->prev.n;
    if (!has_call(x)) return e;
    Expr *both = make_binary(p, neg ? OP_OR : OP_AND, e, x);
    if (both) both->end = p->prev.off + p->prev.n;
    return both;
}

/* IN, LIKE/GLOB, BETWEEN after the left operand (and an optional NOT). */
static Expr *parse_special(Parser *p, Expr *left, bool neg) {
    Token t = p->tok;
    Expr *e;
    if (accept_kw(p, "IN")) {
        e = new_expr(p, EX_IN, left->off);
        e->a = left;
        e->in = arena_alloc(p->a, sizeof *e->in); /* (kept out of every other Expr) */
        if (is_name(&p->tok)) {
            /* x IN table: shorthand for x IN (SELECT * FROM table) */
            Select *s = arena_alloc(p->a, sizeof(Select));
            s->ncols = 1;
            s->cols = arena_alloc(p->a, sizeof(ResultCol));
            s->cols[0].e = new_expr(p, EX_STAR, p->tok.off);
            s->cols[0].text = "*";
            s->nfrom = 1;
            s->from = arena_alloc(p->a, sizeof(FromItem));
            if (!parse_in_source(p, &s->from[0])) return NULL;
            e->sub = s;
            e->negated = neg;
            e->end = p->prev.off + p->prev.n;
            if ((e->rown = row_width(left))) left->rown = e->rown; /* (a, b) IN t: t's columns */
            return e;
        }
        if (!expect_op(p, "(")) return NULL;
        if (is_query_start(&p->tok)) {
            e->sub = parse_query(p);
            if (!e->sub || !expect_op(p, ")")) return NULL;
            e->negated = neg;
            e->end = p->prev.off + p->prev.n;
            if ((e->rown = row_width(left))) left->rown = e->rown; /* (a, b) IN (SELECT x, y …) */
            return e;
        }
        VEC(Expr *) args = {0};
        if (!tok_is_op(&p->tok, ")")) {
            for (;;) {
                Expr *x = parse_expr(p, 0);
                if (!x) break;
                vec_push(&args, x);
                if (!accept_op(p, ",")) break;
            }
        }
        if (!failed(p)) expect_op(p, ")");
        if (!failed(p) && args.len == 1 && args.items[0]->kind == EX_SUBQUERY) { /* x IN ((SELECT …)) is x IN (SELECT …), as in SQLite */
            e->sub = args.items[0]->sub;
            e->sub->one_row = false;
            vec_free(&args);
            e->negated = neg;
            e->end = p->prev.off + p->prev.n;
            if ((e->rown = row_width(left))) left->rown = e->rown;
            return e;
        }
        e->nargs = (int)args.len;
        e->args = arena_alloc(p->a, sizeof(Expr *) * (args.len + 1));
        if (args.len) memcpy(e->args, args.items, sizeof(Expr *) * args.len);
        vec_free(&args);
        if (failed(p)) return NULL;
        if (!e->nargs) return in_nothing(p, left, neg);
        if ((e->rown = row_width(left))) { /* (a, b) IN ((1, 2), (3, 4)) */
            for (int i = 0; i < e->nargs; i++) {
                Expr *xs[2] = {left, e->args[i]};
                if (row_operands(p, xs, 2, e->args[i]->off) < 0) return NULL;
            }
            rows_as_values(p, e);
        }
    } else if (tok_is_kw(&t, "LIKE") || tok_is_kw(&t, "GLOB")) {
        advance(p);
        e = new_expr(p, EX_LIKE, left->off);
        e->glob = tok_is_kw(&t, "GLOB");
        e->a = left;
        e->b = parse_expr(p, PREC_EQ + 1);
        if (!e->b) return NULL;
        if (accept_kw(p, "ESCAPE")) {
            e->c = parse_expr(p, PREC_EQ + 1);
            if (!e->c) return NULL;
        }
    } else if (accept_kw(p, "REGEXP")) { /* (SQLite calls regexp(pattern, x), which nobody has defined) */
        e = new_expr(p, EX_FUNC, p->prev.off);
        e->name = "regexp";
        e->nargs = 2;
        e->args = arena_alloc(p->a, sizeof(Expr *) * 3);
        e->args[1] = left;
        if (!(e->args[0] = parse_expr(p, PREC_EQ + 1))) return NULL;
    } else if (accept_kw(p, "MATCH")) {
        e = new_expr(p, EX_MATCH, left->off);
        e->a = left;
        e->b = parse_expr(p, PREC_EQ + 1);
        if (!e->b) return NULL;
    } else if (accept_kw(p, "BETWEEN")) {
        e = new_expr(p, EX_BETWEEN, left->off);
        e->a = left;
        e->b = parse_expr(p, PREC_EQ + 1);
        if (!e->b) return NULL;
        if (!accept_kw(p, "AND")) return syntax_error(p, "AND");
        e->c = parse_expr(p, PREC_EQ + 1);
        if (!e->c) return NULL;
    } else {
        return syntax_error(p, "IN, LIKE, GLOB, MATCH or BETWEEN");
    }
    e->negated = neg;
    e->end = p->prev.off + p->prev.n;
    if (e->kind == EX_BETWEEN) {
        Expr *xs[3] = {e->a, e->b, e->c};
        if ((e->rown = row_operands(p, xs, 3, e->off)) < 0) return NULL;
    }
    return e;
}

static bool same_operand(const Expr *a, const Expr *b) {
    if (a->kind != b->kind) return false;
    if (a->kind == EX_COLUMN) {
        const size_t n = strlen(a->name);
        if (strlen(b->name) != n || ascii_casecmp_n(a->name, n, b->name, n) != 0 || !a->table != !b->table) return false;
        return !a->table || ascii_casecmp_n(a->table, strlen(a->table), b->table, strlen(b->table)) == 0;
    }
    return a->kind == EX_LITERAL && a->lit.type == b->lit.type && a->truefalse == b->truefalse && !a->bound && !b->bound && value_compare(a->lit, b->lit) == 0;
}

/* column = column, column = constant */
static bool plain_equal(const Expr *e) {
    if (e->kind != EX_BINARY || e->op != OP_EQ) return false;
    const ExprKind a = e->a->kind, b = e->b->kind;
    return (a == EX_COLUMN && (b == EX_COLUMN || b == EX_LITERAL)) || (a == EX_LITERAL && b == EX_COLUMN);
}

/* Is t one of the AND terms in every side of the OR e? */
static bool in_all_sides(const Expr *e, const Expr *t) {
    if (e->kind == EX_BINARY && e->op == OP_OR) return in_all_sides(e->a, t) && in_all_sides(e->b, t);
    if (e->kind == EX_BINARY && e->op == OP_AND) return in_all_sides(e->a, t) || in_all_sides(e->b, t);
    return plain_equal(e) && ((same_operand(e->a, t->a) && same_operand(e->b, t->b)) || (same_operand(e->a, t->b) && same_operand(e->b, t->a)));
}

/* (a = b AND x) OR (a = b AND y) says a = b, too: those terms of the first
 * side of the OR e that all others have go to *add, for a join or an index
 * to use. */
static void or_common_terms(Parser *p, const Expr *e, const Expr *side, Expr **add) {
    if (side->kind == EX_BINARY && side->op == OP_OR) {
        or_common_terms(p, e, side->a, add);
    } else if (side->kind == EX_BINARY && side->op == OP_AND) {
        or_common_terms(p, e, side->a, add);
        or_common_terms(p, e, side->b, add);
    } else if (plain_equal(side) && in_all_sides(e, side)) {
        Expr *l = new_expr(p, side->a->kind, side->a->off), *r = new_expr(p, side->b->kind, side->b->off);
        *l = *side->a;
        *r = *side->b;
        Expr *t = make_binary(p, OP_EQ, l, r);
        if (!t) return;
        t->factored = true;
        *add = *add ? make_binary(p, OP_AND, *add, t) : t;
    }
}

/* Does e, a row value perhaps, read a column, or a subquery that may? */
static bool reads_columns(const Expr *e) {
    if (!e) return false;
    if (e->kind == EX_COLUMN || e->sub || reads_columns(e->a) || reads_columns(e->b) || reads_columns(e->c)) return true;
    for (int i = 0; i < e->nargs; i++) {
        if (reads_columns(e->args[i])) return true;
    }
    return false;
}

/* w, of WHERE or ON, with the terms that follow from its row comparisons and
 * ORs. (a, b) > (x, y) [AND …]: a >= x holds too (<, <=: a <= x) when
 * the row comparison does, so it is added as a term of its own for index
 * ranges (keyset pages); only a column against a constant first, and as SQLite only if all of the other side is constant. */
Expr *row_implied_terms(Parser *p, Expr *w) {
    Expr *add = NULL;
    VEC(Expr *) stack = {0};
    if (w) vec_push(&stack, w);
    while (stack.len && !failed(p)) {
        Expr *e = stack.items[--stack.len];
        if (e->kind == EX_BINARY && e->op == OP_AND) {
            vec_push(&stack, e->a);
            vec_push(&stack, e->b);
            continue;
        }
        if (e->kind == EX_BINARY && e->op == OP_OR) or_common_terms(p, e, e, &add);
        if (e->kind != EX_ROWCMP || e->op < OP_LT || e->a->kind != EX_ROW || e->b->kind != EX_ROW) continue;
        const Expr *c = e->a->args[0], *k = e->b->args[0];
        bool flip = false;
        if (c->kind != EX_COLUMN) {
            const Expr *x = c;
            c = k;
            k = x;
            flip = true;
        }
        if (c->kind != EX_COLUMN || reads_columns(flip ? e->a : e->b)) continue;
        bool less = e->op == OP_LT || e->op == OP_LE;
        if (flip) less = !less;
        Expr *t = make_binary(p, less ? OP_LE : OP_GE, ast_copy_expr(p->a, c, NULL, NULL), ast_copy_expr(p->a, k, NULL, NULL));
        if (!t) break;
        add = add ? make_binary(p, OP_AND, add, t) : t;
    }
    vec_free(&stack);
    if (failed(p)) return NULL;
    if (!add) return w;
    Expr *r = make_binary(p, OP_AND, add, w); /* (the cheap test first) */
    if (r) {
        r->off = w->off;
        r->end = w->end;
    }
    return r;
}

Expr *parse_expr(Parser *p, int min_prec) {
    if (++p->depth > PARSER_MAX_DEPTH) {
        too_deep(p);
        p->depth--;
        return NULL;
    }
    Expr *left = parse_prefix(p);
    while (left && !failed(p)) {
        /* `,` and `)` (the end of most VALUES terms) continue nothing */
        if (p->tok.kind == TK_OP && p->tok.n == 1 && (p->tok.p[0] == ',' || p->tok.p[0] == ')')) break;
        /* IS [NOT], ISNULL, NOTNULL, NOT NULL at equality level */
        if (min_prec <= PREC_EQ && tok_is_kw(&p->tok, "IS")) {
            advance(p);
            OpKind op = accept_kw(p, "NOT") ? OP_ISNOT : OP_IS;
            /* IS [NOT] DISTINCT FROM: IS NOT / IS (SQLite 3.39+) */
            if (accept_kw(p, "DISTINCT")) {
                if (!accept_kw(p, "FROM")) return syntax_error(p, "FROM after IS [NOT] DISTINCT");
                op = op == OP_IS ? OP_ISNOT : OP_IS;
            }
            Expr *r = parse_expr(p, PREC_EQ + 1);
            if (!r) return NULL;
            if (r->kind == EX_LITERAL && r->truefalse && left->kind != EX_ROW) { /* x IS TRUE: (x AND 1) IS 1 */
                Expr *one = new_expr(p, EX_LITERAL, left->off);
                one->lit = v_int(1);
                one->truefalse = true;
                left = make_binary(p, OP_AND, left, one);
                if (!left) return NULL;
            }
            left = make_binary(p, op, left, r);
            continue;
        }
        if (min_prec <= PREC_EQ && (tok_is_kw(&p->tok, "IN") || tok_is_kw(&p->tok, "LIKE") ||
                                    tok_is_kw(&p->tok, "GLOB") || tok_is_kw(&p->tok, "BETWEEN") ||
                                    tok_is_kw(&p->tok, "MATCH") || tok_is_kw(&p->tok, "REGEXP") ||
                                    tok_is_kw(&p->tok, "NOT"))) {
            bool neg = accept_kw(p, "NOT");
            if (neg && accept_kw(p, "NULL")) {
                Expr *r = new_expr(p, EX_LITERAL, p->prev.off);
                r->end = p->prev.off + p->prev.n;
                left = make_binary(p, OP_ISNOT, left, r);
                continue;
            }
            left = fin(p, parse_special(p, left, neg));
            continue;
        }
        if (min_prec < PREC_UNARY && tok_is_kw(&p->tok, "COLLATE")) { /* postfix, tighter than any binary operator, looser than -x */
            Token ct = p->tok;
            advance(p);
            int coll = p->tok.kind == TK_IDENT || p->tok.kind == TK_QIDENT || p->tok.kind == TK_STRING
                           ? collation_find(tok_name(p, &p->tok), strlen(tok_name(p, &p->tok)))
                           : -1;
            if (coll < 0) {
                if (p->tok.kind == TK_IDENT || p->tok.kind == TK_QIDENT) {
                    db_error(p->err, "syntax_error", p->tok.off, "no such collation sequence: %.*s", (int)p->tok.n,
                             p->tok.p);
                    db_error_hint(p->err, "collations: BINARY, NOCASE, RTRIM");
                    return NULL;
                }
                return syntax_error(p, "a collation name");
            }
            Expr *c = new_expr(p, EX_COLLATE, left->off);
            c->a = left;
            c->coll = coll;
            advance(p);
            c->end = p->prev.off + p->prev.n;
            (void)ct;
            left = fin(p, c);
            continue;
        }
        if (min_prec <= PREC_EQ && (tok_is_kw(&p->tok, "ISNULL") || tok_is_kw(&p->tok, "NOTNULL"))) {
            OpKind op = tok_is_kw(&p->tok, "ISNULL") ? OP_IS : OP_ISNOT;
            Token t = p->tok;
            advance(p);
            Expr *r = new_expr(p, EX_LITERAL, t.off);
            r->end = t.off + t.n;
            left = make_binary(p, op, left, r);
            continue;
        }
        const BinOp *found = NULL;
        const Token *tk = &p->tok;
        for (size_t i = 0; i < sizeof binops / sizeof *binops && (tk->kind == TK_OP || tk->kind == TK_IDENT); i++) {
            const BinOp *b = &binops[i];
            if (tk->n != b->n || (tk->kind == TK_IDENT) != b->kw) continue;
            if (b->kw ? ascii_casecmp_n(tk->p, tk->n, b->text, b->n) == 0 : memcmp(tk->p, b->text, b->n) == 0) {
                found = b;
                break;
            }
        }
        if (!found || found->prec < min_prec) break;
        advance(p);
        Expr *r = parse_expr(p, found->prec + 1);
        if (!r) {
            left = NULL;
            break;
        }
        left = make_binary(p, found->op, left, r);
    }
    p->depth--;
    return failed(p) ? NULL : left;
}
