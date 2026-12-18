#include "parser.h"
#include "catalog.h"
#include "lexer.h"
#include "util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct Parser {
    Arena *a;
    Lexer lx;
    Token tok;      /* current token */
    Token prev;     /* last consumed token */
    DbError *err;
    int depth;
} Parser;

static void advance(Parser *p) {
    p->prev = p->tok;
    p->tok = lexer_next(&p->lx);
}

static bool failed(Parser *p) { return p->err->set; }

static void describe_tok(const Token *t, char *buf, size_t n) {
    if (t->kind == TK_EOF) {
        snprintf(buf, n, "end of input");
    } else {
        int len = t->n > 40 ? 40 : (int)t->n;
        snprintf(buf, n, "'%.*s'", len, t->p);
    }
}

static void *syntax_error(Parser *p, const char *expected) {
    char found[64];
    describe_tok(&p->tok, found, sizeof found);
    if (p->tok.kind == TK_ERROR) {
        db_error(p->err, "syntax_error", p->tok.off, "unrecognized token: %s", found);
    } else {
        db_error(p->err, "syntax_error", p->tok.off, "near %s: syntax error", found);
    }
    db_error_hint(p->err, "expected %s, found %s", expected, found);
    return NULL;
}

static bool accept_kw(Parser *p, const char *kw) {
    if (tok_is_kw(&p->tok, kw)) {
        advance(p);
        return true;
    }
    return false;
}

static bool accept_op(Parser *p, const char *op) {
    if (tok_is_op(&p->tok, op)) {
        advance(p);
        return true;
    }
    return false;
}

static bool expect_op(Parser *p, const char *op) {
    if (accept_op(p, op)) return true;
    char want[16];
    snprintf(want, sizeof want, "'%s'", op);
    syntax_error(p, want);
    return false;
}

static Expr *new_expr(Parser *p, ExprKind k, uint32_t off) {
    Expr *e = arena_alloc(p->a, sizeof(Expr));
    e->kind = k;
    e->off = off;
    return e;
}

/* Name from an identifier token, with quotes removed and "" unescaped. */
static const char *tok_name(Parser *p, const Token *t) {
    if (t->kind != TK_QIDENT) return arena_strndup(p->a, t->p, t->n);
    char q = t->p[0] == '[' ? ']' : t->p[0];
    char *out = arena_alloc_raw(p->a, t->n);
    size_t o = 0;
    for (size_t i = 1; i + 1 < t->n; i++) {
        out[o++] = t->p[i];
        if (t->p[i] == q && q != ']' && i + 2 < t->n && t->p[i + 1] == q) i++;
    }
    out[o] = 0;
    return out;
}

static Value string_literal(Parser *p, const Token *t) {
    char *out = arena_alloc_raw(p->a, t->n);
    size_t o = 0;
    for (size_t i = 1; i + 1 < t->n; i++) {
        out[o++] = t->p[i];
        if (t->p[i] == '\'') i++;
    }
    out[o] = 0;
    return v_text(out, (uint32_t)o);
}

static int hexval(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool blob_literal(Parser *p, const Token *t, Value *out) {
    /* X'....' : hex digits between the quotes */
    size_t nhex = t->n - 3;
    const char *h = t->p + 2;
    if (nhex % 2) return false;
    char *b = arena_alloc_raw(p->a, nhex / 2 + 1);
    for (size_t i = 0; i < nhex; i += 2) {
        int hi = hexval(h[i]), lo = hexval(h[i + 1]);
        if (hi < 0 || lo < 0) return false;
        b[i / 2] = (char)(hi << 4 | lo);
    }
    *out = v_blob(b, (uint32_t)(nhex / 2));
    return true;
}

static bool integer_literal(const Token *t, Value *out) {
    if (t->n > 2 && t->p[0] == '0' && (t->p[1] == 'x' || t->p[1] == 'X')) {
        if (t->n - 2 > 16) return false;
        uint64_t v = 0;
        for (size_t i = 2; i < t->n; i++) v = v << 4 | (uint64_t)hexval(t->p[i]);
        *out = v_int((int64_t)v);
        return true;
    }
    *out = text_to_number(t->p, t->n, NULL);
    return true;
}

static Expr *parse_expr(Parser *p, int min_prec);
static Expr *parse_special(Parser *p, Expr *left, bool neg);

static Expr *parse_function(Parser *p, const Token *name_tok) {
    Expr *e = new_expr(p, EX_FUNC, name_tok->off);
    e->name = tok_name(p, name_tok);
    advance(p); /* ( */
    VEC(Expr *) args = {0};
    if (accept_op(p, "*")) {
        e->star_arg = true;
    } else if (!tok_is_op(&p->tok, ")")) {
        if (accept_kw(p, "DISTINCT")) e->distinct = true;
        for (;;) {
            Expr *arg = parse_expr(p, 0);
            if (!arg) break;
            vec_push(&args, arg);
            if (!accept_op(p, ",")) break;
        }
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
    e->end = p->prev.off + p->prev.n;
    return e;
}

static const char *parse_type_name(Parser *p);

static Expr *parse_case(Parser *p) {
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
    return e;
}

static Expr *parse_cast(Parser *p) {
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

static Expr *parse_primary(Parser *p) {
    Token t = p->tok;
    Expr *e;
    switch (t.kind) {
    case TK_INTEGER:
    case TK_FLOAT:
        e = new_expr(p, EX_LITERAL, t.off);
        if (t.kind == TK_FLOAT) {
            e->lit = text_to_number(t.p, t.n, NULL);
            if (e->lit.type == VT_INT) e->lit = v_real((double)e->lit.u.i);
        } else if (!integer_literal(&t, &e->lit)) {
            db_error(p->err, "syntax_error", t.off, "hex literal too big: %.*s", (int)t.n, t.p);
            return NULL;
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
        if (tok_is_kw(&t, "NULL") || tok_is_kw(&t, "TRUE") || tok_is_kw(&t, "FALSE")) {
            e = new_expr(p, EX_LITERAL, t.off);
            if (tok_is_kw(&t, "TRUE")) e->lit = v_int(1);
            else if (tok_is_kw(&t, "FALSE")) e->lit = v_int(0);
            else e->lit = v_null();
            advance(p);
            return e;
        }
        if (tok_is_kw(&t, "CASE")) return parse_case(p);
        if (tok_is_kw(&t, "CAST")) return parse_cast(p);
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
            if (p->tok.kind != TK_IDENT && p->tok.kind != TK_QIDENT) {
                return syntax_error(p, "a column name");
            }
            e->table = e->name;
            e->name = tok_name(p, &p->tok);
            advance(p);
        }
        return e;
    }
    case TK_OP:
        if (tok_is_op(&t, "(")) {
            advance(p);
            e = parse_expr(p, 0);
            if (!e || !expect_op(p, ")")) return NULL;
            return e;
        }
        break;
    default: break;
    }
    return syntax_error(p, "an expression");
}

typedef struct BinOp {
    const char *text;
    bool kw;
    OpKind op;
    int prec;
} BinOp;

static const BinOp binops[] = {
    {"OR", true, OP_OR, 1},      {"AND", true, OP_AND, 2},
    {"=", false, OP_EQ, 4},      {"==", false, OP_EQ, 4},
    {"!=", false, OP_NE, 4},     {"<>", false, OP_NE, 4},
    {"<", false, OP_LT, 5},      {"<=", false, OP_LE, 5},
    {">", false, OP_GT, 5},      {">=", false, OP_GE, 5},
    {"&", false, OP_BITAND, 6},  {"|", false, OP_BITOR, 6},
    {"<<", false, OP_SHL, 6},    {">>", false, OP_SHR, 6},
    {"+", false, OP_ADD, 7},     {"-", false, OP_SUB, 7},
    {"*", false, OP_MUL, 8},     {"/", false, OP_DIV, 8},
    {"%", false, OP_MOD, 8},     {"||", false, OP_CONCAT, 9},
};

#define PREC_NOT 3
#define PREC_EQ 4
#define PREC_UNARY 11

static Expr *make_binary(Parser *p, OpKind op, Expr *l, Expr *r) {
    Expr *e = new_expr(p, EX_BINARY, l->off);
    e->op = op;
    e->a = l;
    e->b = r;
    e->end = r->end;
    return e;
}

static Expr *parse_prefix(Parser *p) {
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
    /* -9223372036854775808 is the smallest integer, not a real */
    if (op == OP_NEG && a->kind == EX_LITERAL && a->lit.type == VT_REAL &&
        a->lit.u.r == 9223372036854775808.0 && p->prev.kind == TK_INTEGER) {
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

/* IN, LIKE/GLOB, BETWEEN after the left operand (and an optional NOT). */
static Expr *parse_special(Parser *p, Expr *left, bool neg) {
    Token t = p->tok;
    Expr *e;
    if (accept_kw(p, "IN")) {
        e = new_expr(p, EX_IN, left->off);
        e->a = left;
        if (!expect_op(p, "(")) return NULL;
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
        e->nargs = (int)args.len;
        e->args = arena_alloc(p->a, sizeof(Expr *) * (args.len + 1));
        if (args.len) memcpy(e->args, args.items, sizeof(Expr *) * args.len);
        vec_free(&args);
        if (failed(p)) return NULL;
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
    } else if (accept_kw(p, "BETWEEN")) {
        e = new_expr(p, EX_BETWEEN, left->off);
        e->a = left;
        e->b = parse_expr(p, PREC_EQ + 1);
        if (!e->b) return NULL;
        if (!accept_kw(p, "AND")) return syntax_error(p, "AND");
        e->c = parse_expr(p, PREC_EQ + 1);
        if (!e->c) return NULL;
    } else {
        return syntax_error(p, "IN, LIKE, GLOB or BETWEEN");
    }
    e->negated = neg;
    e->end = p->prev.off + p->prev.n;
    return e;
}

static Expr *parse_expr(Parser *p, int min_prec) {
    if (++p->depth > PARSER_MAX_DEPTH) {
        db_error(p->err, "too_complex", p->tok.off, "expression nested too deeply");
        db_error_hint(p->err, "the limit is %d nested expressions; split the query", PARSER_MAX_DEPTH);
        p->depth--;
        return NULL;
    }
    Expr *left = parse_prefix(p);
    while (left && !failed(p)) {
        /* IS [NOT], ISNULL, NOTNULL, NOT NULL at equality level */
        if (min_prec <= PREC_EQ && tok_is_kw(&p->tok, "IS")) {
            advance(p);
            OpKind op = accept_kw(p, "NOT") ? OP_ISNOT : OP_IS;
            Expr *r = parse_expr(p, PREC_EQ + 1);
            if (!r) return NULL;
            left = make_binary(p, op, left, r);
            continue;
        }
        if (min_prec <= PREC_EQ && (tok_is_kw(&p->tok, "IN") || tok_is_kw(&p->tok, "LIKE") ||
                                    tok_is_kw(&p->tok, "GLOB") || tok_is_kw(&p->tok, "BETWEEN") ||
                                    tok_is_kw(&p->tok, "NOT"))) {
            bool neg = accept_kw(p, "NOT");
            if (neg && accept_kw(p, "NULL")) {
                Expr *r = new_expr(p, EX_LITERAL, p->prev.off);
                r->end = p->prev.off + p->prev.n;
                left = make_binary(p, OP_ISNOT, left, r);
                continue;
            }
            left = parse_special(p, left, neg);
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
        for (size_t i = 0; i < sizeof binops / sizeof *binops; i++) {
            const BinOp *b = &binops[i];
            if (b->kw ? tok_is_kw(&p->tok, b->text) : tok_is_op(&p->tok, b->text)) {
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

static Select *parse_select(Parser *p) {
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
    if (accept_kw(p, "FROM")) {
        if (!parse_name(p, &s->from, &s->from_off, "a table name")) return NULL;
        if (accept_op(p, "(")) {
            s->from_func = true;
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
            s->nfrom_args = (int)args.len;
            s->from_args = arena_alloc(p->a, sizeof(Expr *) * (args.len + 1));
            if (args.len) memcpy(s->from_args, args.items, sizeof(Expr *) * args.len);
            vec_free(&args);
            if (failed(p)) return NULL;
        }
        /* optional table alias (used from stage 4 on) */
        if (accept_kw(p, "AS") || (p->tok.kind == TK_IDENT && !is_reserved_after_expr(&p->tok) &&
                                   !tok_is_kw(&p->tok, "JOIN") && !tok_is_kw(&p->tok, "LEFT") &&
                                   !tok_is_kw(&p->tok, "INNER") && !tok_is_kw(&p->tok, "CROSS"))) {
            if (p->tok.kind != TK_IDENT && p->tok.kind != TK_QIDENT) return syntax_error(p, "an alias");
            advance(p);
        }
    }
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
        if (failed(p)) return NULL;
    }
    if (accept_kw(p, "LIMIT")) {
        s->limit = parse_expr(p, 0);
        if (!s->limit) return NULL;
        if (accept_kw(p, "OFFSET")) {
            s->offset = parse_expr(p, 0);
            if (!s->offset) return NULL;
        } else if (accept_op(p, ",")) {
            /* LIMIT offset, count */
            s->offset = s->limit;
            s->limit = parse_expr(p, 0);
            if (!s->limit) return NULL;
        }
    }
    return s;
}

/* Declared type: any words, plus an optional (n) or (n, m). */
static const char *parse_type_name(Parser *p) {
    if (p->tok.kind != TK_IDENT && p->tok.kind != TK_QIDENT) return "";
    static const char *stop[] = {"PRIMARY", "NOT", "NULL", "UNIQUE", "CHECK", "DEFAULT",
                                 "COLLATE", "REFERENCES", "GENERATED", "AS", "CONSTRAINT", NULL};
    uint32_t start = p->tok.off, end = start;
    while (p->tok.kind == TK_IDENT || p->tok.kind == TK_QIDENT) {
        bool is_stop = false;
        for (int i = 0; stop[i]; i++) is_stop = is_stop || tok_is_kw(&p->tok, stop[i]);
        if (is_stop) break;
        end = p->tok.off + p->tok.n;
        advance(p);
    }
    if (tok_is_op(&p->tok, "(")) {
        int depth = 0;
        do {
            if (tok_is_op(&p->tok, "(")) depth++;
            if (tok_is_op(&p->tok, ")")) depth--;
            end = p->tok.off + p->tok.n;
            advance(p);
        } while (depth > 0 && p->tok.kind != TK_EOF);
    }
    return arena_strndup(p->a, p->lx.src + start, end - start);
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
    if (!accept_kw(p, "VALUES")) return syntax_error(p, "VALUES");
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
    if (accept_kw(&p, "SELECT")) {
        st->kind = ST_SELECT;
        st->select = parse_select(&p);
        if (!st->select) return NULL;
    } else if (accept_kw(&p, "CREATE")) {
        if (!accept_kw(&p, "TABLE")) return syntax_error(&p, "TABLE");
        st->kind = ST_CREATE_TABLE;
        st->create = parse_create_table(&p);
        if (!st->create) return NULL;
    } else if (accept_kw(&p, "DROP")) {
        if (!accept_kw(&p, "TABLE")) return syntax_error(&p, "TABLE");
        st->kind = ST_DROP_TABLE;
        st->drop = parse_drop_table(&p);
        if (!st->drop) return NULL;
    } else if (accept_kw(&p, "INSERT")) {
        st->kind = ST_INSERT;
        st->insert = parse_insert(&p);
        if (!st->insert) return NULL;
    } else {
        syntax_error(&p, "a statement such as SELECT");
        return NULL;
    }
    while (accept_op(&p, ";")) {}
    if (p.tok.kind != TK_EOF) {
        syntax_error(&p, "end of statement");
        return NULL;
    }
    return st;
}
