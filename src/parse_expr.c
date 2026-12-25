/* Expression parser (Pratt, SQLite precedence) and shared helpers. */
#include "aggregate.h"
#include "parse_int.h"
#include "parser.h"
#include "catalog.h"
#include "util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void advance(Parser *p) {
    p->prev = p->tok;
    p->tok = lexer_next(&p->lx);
}

bool failed(Parser *p) { return p->err->set; }

static void describe_tok(const Token *t, char *buf, size_t n) {
    if (t->kind == TK_EOF) {
        snprintf(buf, n, "end of input");
    } else {
        int len = t->n > 40 ? 40 : (int)t->n;
        snprintf(buf, n, "'%.*s'", len, t->p);
    }
}

void *syntax_error(Parser *p, const char *expected) {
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

void *name_error(Parser *p, const char *expected) {
    syntax_error(p, expected);
    if (is_reserved_word(&p->tok)) {
        const int n = (int)p->tok.n;
        db_error_hint(p->err, "expected %s, found the keyword '%.*s'; as a name it needs quotes: \"%.*s\"", expected, n, p->tok.p, n, p->tok.p);
    }
    return NULL;
}

bool expect_op(Parser *p, const char *op) {
    if (accept_op(p, op)) return true;
    char want[16];
    snprintf(want, sizeof want, "'%s'", op);
    syntax_error(p, want);
    return false;
}

Expr *new_expr(Parser *p, ExprKind k, uint32_t off) {
    Expr *e = arena_alloc(p->a, sizeof(Expr));
    e->kind = k;
    e->off = off;
    return e;
}

static void too_deep(Parser *p) {
    db_error(p->err, "too_complex", p->tok.off, "expression nested too deeply");
    db_error_hint(p->err, "the limit is %d nested expressions; split the query", PARSER_MAX_DEPTH);
}

static int taller(int h, const Expr *e) {
    return e && e->height > h ? e->height : h;
}

/* Sets e->height from its finished operands. Operator chains (1+1+…+1)
 * nest to the left without recursing in the parser, but binding and
 * evaluation recurse once per level, so the height is what is limited;
 * a subquery counts as tall as the tallest expression inside it. */
static Expr *fin(Parser *p, Expr *e) {
    if (!e) return NULL;
    int h = taller(taller(taller(0, e->a), e->b), e->c);
    for (int i = 0; i < e->nargs; i++) h = taller(h, e->args[i]);
    for (int i = 0; i < e->nagg_order; i++) h = taller(h, e->agg_order[i].e);
    if (e->win) {
        for (int i = 0; i < e->win->npart; i++) h = taller(h, e->win->part[i]);
        for (int i = 0; i < e->win->norder; i++) h = taller(h, e->win->order[i].e);
    }
    if (e->sub && e->sub->height > h) h = e->sub->height;
    e->height = h + 1;
    if (e->height > p->qheight) p->qheight = e->height;
    if (e->height > PARSER_MAX_DEPTH && !failed(p)) too_deep(p);
    return e;
}

/* Name from an identifier token, with quotes removed and "" unescaped. */
const char *tok_name(Parser *p, const Token *t) {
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

Value string_literal(Parser *p, const Token *t) {
    char *out = arena_alloc_raw(p->a, t->n);
    size_t o = 0;
    /* runs between doubled quotes copied whole ('' is one quote) */
    const char *s = t->p + 1, *end = t->p + t->n - 1;
    while (s < end) {
        const char *q = memchr(s, '\'', (size_t)(end - s));
        size_t run = q ? (size_t)(q - s) + 1 : (size_t)(end - s);
        memcpy(out + o, s, run);
        o += run;
        s += run + (q ? 1 : 0); /* skip the second quote of '' */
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

/* A number's token without the _ between its digits. */
static Token no_separators(Parser *p, Token t) {
    if (t.n < 3 || !memchr(t.p, '_', t.n)) return t;
    char *s = arena_alloc_raw(p->a, t.n);
    uint32_t n = 0;
    for (uint32_t i = 0; i < t.n; i++) {
        if (t.p[i] != '_') s[n++] = t.p[i];
    }
    t.p = s;
    t.n = n;
    return t;
}

static bool integer_literal(const Token *t, Value *out) {
    if (t->n > 2 && t->p[0] == '0' && (t->p[1] == 'x' || t->p[1] == 'X')) {
        if (t->n - 2 > 16) return false;
        uint64_t v = 0;
        for (size_t i = 2; i < t->n; i++) v = v << 4 | (uint64_t)hexval(t->p[i]);
        *out = v_int((int64_t)v);
        return true;
    }
    if (t->n <= 18) { /* fits an int64: no overflow checks */
        int64_t v = 0;
        for (size_t i = 0; i < t->n; i++) v = v * 10 + (t->p[i] - '0');
        *out = v_int(v);
        return true;
    }
    *out = text_to_number(t->p, t->n, NULL);
    return true;
}

/* A TK_FLOAT token (digits with '.' or an exponent) as a real. */
static Value float_literal(const Token *t) {
    double r = 0;
    parse_double(t->p, t->n, &r);
    return v_real(r);
}

/* The token is 9223372036854775808 (leading zeros allowed, as SQLite). */
static bool is_two_pow63(const Token *t) {
    size_t i = 0;
    while (i + 1 < t->n && t->p[i] == '0') i++;
    return t->n - i == 19 && memcmp(t->p + i, "9223372036854775808", 19) == 0;
}

bool parse_plain_literal(Parser *p, Value *out) {
    Token t = p->tok;
    bool neg = false;
    if (t.kind == TK_OP && t.n == 1 && t.p[0] == '-') {
        neg = true;
        advance(p);
        t = p->tok;
    }
    Value v;
    bool pow63 = false;
    if (t.kind == TK_INTEGER || t.kind == TK_FLOAT) t = no_separators(p, t);
    switch (t.kind) {
    case TK_INTEGER:
        if (!integer_literal(&t, &v)) return false;
        if (neg && t.n > 2 && (t.p[1] == 'x' || t.p[1] == 'X') && v.type == VT_INT && v.u.i == INT64_MIN) {
            return false; /* (parse_expr reports "hex literal too big") */
        }
        pow63 = is_two_pow63(&t);
        break;
    case TK_FLOAT: v = float_literal(&t); break;
    case TK_STRING:
        if (neg) return false;
        v = string_literal(p, &t);
        break;
    case TK_BLOB:
        if (neg || !blob_literal(p, &t, &v)) return false;
        break;
    case TK_IDENT:
        if (neg) return false;
        if (tok_is_kw(&t, "NULL")) v = v_null();
        else if (tok_is_kw(&t, "TRUE")) v = v_int(1);
        else if (tok_is_kw(&t, "FALSE")) v = v_int(0);
        else return false;
        break;
    default: return false;
    }
    advance(p);
    if (!(p->tok.kind == TK_OP && p->tok.n == 1 && (p->tok.p[0] == ',' || p->tok.p[0] == ')'))) return false;
    if (neg) {
        if (pow63) v = v_int(INT64_MIN);
        else if (v.type == VT_INT && v.u.i != INT64_MIN) v = v_int(-v.u.i);
        else if (v.type == VT_REAL) v = v_real(-v.u.r);
        else return false;
    }
    *out = v;
    return true;
}

int parse_literal_row(Parser *p, Value *out, int cap) {
    if (!(p->tok.kind == TK_OP && p->tok.n == 1 && p->tok.p[0] == '(')) return -1;
    const char *s = p->lx.src;
    size_t n = p->lx.len, i = p->tok.off + 1;
    int nv = 0;
    for (;;) {
        i = lexer_space_end(s, n, i);
        if (i >= n || nv == cap) return -1;
        bool neg = false, pow63 = false;
        if (s[i] == '-') {
            neg = true;
            i = lexer_space_end(s, n, i + 1);
            if (i >= n) return -1;
        }
        char c = s[i];
        Value v;
        size_t j = i;
        int64_t acc = 0;
        while (j < n && j - i < 18 && s[j] >= '0' && s[j] <= '9') acc = acc * 10 + (s[j++] - '0');
        if (j > i && (j >= n || (s[j] != '.' && !lexer_name_char(s[j])))) { /* (a 19th digit is a name char) */
            /* a decimal integer of at most 18 digits, as integer_literal reads it
             * (a 0x prefix or an exponent glue a letter on: not here) */
            v = v_int(acc);
            i = j;
        } else if ((c >= '0' && c <= '9') || (c == '.' && i + 1 < n && s[i + 1] >= '0' && s[i + 1] <= '9')) {
            size_t end;
            TokKind k = lexer_decimal(s, n, i, &end);
            if (k == TK_ERROR) return -1;
            Token t = {k, (uint32_t)i, (uint32_t)(end - i), s + i};
            if (k == TK_INTEGER) {
                if (!integer_literal(&t, &v)) return -1;
                pow63 = is_two_pow63(&t);
            } else {
                v = float_literal(&t);
            }
            i = end;
        } else if (c == '\'' && !neg) {
            size_t end = lexer_string_end(s, n, i);
            if (!end) return -1;
            Token t = {TK_STRING, (uint32_t)i, (uint32_t)(end - i), s + i};
            v = string_literal(p, &t);
            i = end;
        } else if (lexer_name_start(c) && !neg && c != 'x' && c != 'X') { /* (X'…': a blob) */
            size_t end = lexer_name_end(s, n, i);
            Token t = {TK_IDENT, (uint32_t)i, (uint32_t)(end - i), s + i};
            if (tok_is_kw(&t, "NULL")) v = v_null();
            else if (tok_is_kw(&t, "TRUE")) v = v_int(1);
            else if (tok_is_kw(&t, "FALSE")) v = v_int(0);
            else return -1;
            i = end;
        } else {
            return -1;
        }
        if (neg) { /* as parse_plain_literal */
            if (pow63) v = v_int(INT64_MIN);
            else if (v.type == VT_INT && v.u.i != INT64_MIN) v = v_int(-v.u.i);
            else if (v.type == VT_REAL) v = v_real(-v.u.r);
            else return -1;
        }
        out[nv++] = v;
        i = lexer_space_end(s, n, i);
        if (i >= n) return -1;
        if (s[i] == ',') {
            i++;
            continue;
        }
        if (s[i] != ')') return -1;
        break;
    }
    p->prev = (Token){TK_OP, (uint32_t)i, 1, s + i};
    p->lx.pos = i + 1;
    p->tok = lexer_next(&p->lx);
    return nv;
}

static bool is_query_start(const Token *t) {
    return tok_is_kw(t, "SELECT") || tok_is_kw(t, "VALUES") || tok_is_kw(t, "WITH");
}

static Expr *parse_special(Parser *p, Expr *left, bool neg);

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

static Expr *parse_function(Parser *p, const Token *name_tok) {
    Expr *e = new_expr(p, EX_FUNC, name_tok->off);
    e->name = tok_name(p, name_tok);
    advance(p); /* ( */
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
    return e;
}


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
    if (e->a) { /* CASE (a, b) WHEN (x, y) …: row values */
        Expr **xs = arena_alloc(p->a, sizeof(Expr *) * (size_t)(e->nargs / 2 + 1));
        xs[0] = e->a;
        for (int i = 0; i + 1 < e->nargs; i += 2) xs[1 + i / 2] = e->args[i];
        if ((e->rown = row_operands(p, xs, 1 + e->nargs / 2, e->off)) < 0) return NULL;
    }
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

/* SQLite keywords that are never names (no fallback to an identifier):
 * as a bare word where an expression starts they are a syntax error. */
bool is_reserved_word(const Token *t) {
    /* by length (2..13), so most names compare against nothing; the usual ones first */
    static const char *const words[14] = {
        [2] = "AS ON IN IS OR TO ",
        [3] = "AND SET NOT ALL ADD ",
        [4] = "FROM JOIN NULL INTO CASE WHEN THEN ELSE DROP ",
        [5] = "WHERE ORDER GROUP LIMIT TABLE UNION USING INDEX CHECK ALTER ",
        [6] = "COMMIT CREATE DELETE ESCAPE EXCEPT EXISTS HAVING INSERT ISNULL SELECT UNIQUE UPDATE VALUES ",
        [7] = "BETWEEN COLLATE DEFAULT FOREIGN NOTHING NOTNULL PRIMARY ",
        [8] = "DISTINCT ",
        [9] = "INTERSECT RETURNING ",
        [10] = "CONSTRAINT DEFERRABLE REFERENCES ",
        [11] = "TRANSACTION ",
        [12] = "",
        [13] = "AUTOINCREMENT ",
    };
    /* … and their first letters (bit 0: A) */
    static const uint32_t firsts[14] = {0x0, 0x0, 0x84101, 0x42001, 0x48233c, 0x584945, 0x34019c, 0xa02e, 0x8, 0x20100, 0x2000c, 0x80000, 0x0, 0x1};
    if (t->kind != TK_IDENT || t->n < 2 || t->n > 13) return false;
    const unsigned first = ((unsigned char)t->p[0] & ~0x20u) - 'A';
    if (first > 25 || !(firsts[t->n] >> first & 1)) return false;
    for (const char *w = words[t->n]; *w; w += t->n + 1) {
        uint32_t k = 0;
        while (k < t->n && (t->p[k] & ~0x20) == w[k]) k++;
        if (k == t->n) return true;
    }
    return false;
}

/* The index of parameter token t (SQLite's numbering: `?` = largest so
 * far + 1, ?NNN = NNN, a name keeps the index it got first); 0 on error. */
static int param_index(Parser *p, const Token *t) {
    int idx;
    if (t->p[0] == '?') {
        if (t->n == 1) {
            idx = p->param_max + 1;
        } else {
            long v = 0;
            for (uint32_t i = 1; i < t->n && v <= 32766; i++) v = v * 10 + (t->p[i] - '0');
            if (v < 1 || v > 32766) {
                db_error(p->err, "syntax_error", t->off, "variable number must be between ?1 and ?32766");
                return 0;
            }
            idx = (int)v;
        }
    } else {
        for (int i = 0; i < p->param_max && i < p->pnames_cap; i++) {
            if (p->pnames[i] && p->pname_lens[i] == t->n && memcmp(p->pnames[i], t->p, t->n) == 0) return i + 1;
        }
        idx = p->param_max + 1;
    }
    if (idx > 32766) {
        db_error(p->err, "too_complex", t->off, "too many SQL variables (at most 32766)");
        return 0;
    }
    if (idx > p->pnames_cap) { /* grow the name table to cover idx */
        int cap = p->pnames_cap ? p->pnames_cap : 8;
        while (cap < idx) cap *= 2;
        const char **nn = arena_alloc(p->a, sizeof *nn * (size_t)cap);
        uint32_t *nl = arena_alloc(p->a, sizeof *nl * (size_t)cap);
        if (p->pnames_cap) {
            memcpy(nn, p->pnames, sizeof *nn * (size_t)p->pnames_cap);
            memcpy(nl, p->pname_lens, sizeof *nl * (size_t)p->pnames_cap);
        }
        p->pnames = nn;
        p->pname_lens = nl;
        p->pnames_cap = cap;
    }
    if (t->p[0] != '?') {
        p->pnames[idx - 1] = t->p;
        p->pname_lens[idx - 1] = t->n;
    }
    if (idx > p->param_max) p->param_max = idx;
    return idx;
}

Expr *parse_param(Parser *p) {
    Token t = p->tok;
    int idx = param_index(p, &t);
    if (!idx) return NULL;
    const Params *pv = p->params;
    if (p->in_trigger) {
        db_error(p->err, "syntax_error", t.off, "trigger cannot use variables");
        db_error_hint(p->err, "expected values, or NEW.column and OLD.column, found '%.*s'", (int)t.n, t.p);
        return NULL;
    }
    if (!pv) {
        db_error(p->err, "wrong_argument_count", t.off, "no value for parameter %.*s", (int)t.n, t.p);
        db_error_hint(p->err, "a statement with parameters needs values for them: send it with ./minidb --requests "
                              "and \"params\", or write the values into the SQL");
        return NULL;
    }
    Value v;
    if (pv->all_null) {
        v = v_null();
    } else if (pv->sites) {
        v = v_int(PARAM_MARK + idx);
    } else if (pv->names) {
        bool found = false;
        if (t.p[0] != '?') {
            for (int pass = 0; pass < 2 && !found; pass++) { /* "name", then ":name" */
                const char *nm = pass ? t.p : t.p + 1;
                uint32_t nn = pass ? t.n : t.n - 1;
                for (int i = 0; i < pv->n; i++) {
                    if (pv->name_lens[i] == nn && memcmp(pv->names[i], nm, nn) == 0) {
                        v = pv->vals[i];
                        found = true;
                        break;
                    }
                }
            }
        }
        if (!found) {
            db_error(p->err, "wrong_argument_count", t.off, "no value for parameter %.*s", (int)t.n, t.p);
            if (t.p[0] == '?') {
                db_error_hint(p->err, "a parameter written %.*s takes its value from a list: \"params\": [...]",
                              (int)t.n, t.p);
            } else {
                db_error_hint(p->err, "add \"%.*s\" to the \"params\" object", (int)t.n - 1, t.p + 1);
            }
            return NULL;
        }
    } else {
        if (idx > pv->n) {
            db_error(p->err, "wrong_argument_count", t.off, "no value for parameter %.*s (%d given)", (int)t.n, t.p,
                     pv->n);
            db_error_hint(p->err, "expected a value for each parameter; this one is number %d", idx);
            return NULL;
        }
        v = pv->vals[idx - 1];
    }
    Expr *e = new_expr(p, EX_LITERAL, t.off);
    e->lit = v;
    e->bound = true;
    if (pv->sites) vec_push(&pv->sites->v, ((ParamSite){e, idx, t.p, t.n}));
    advance(p);
    return e;
}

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

/* An integer literal 0 as written (not FALSE, 0.0 or '0'). */
static bool int_zero(const Parser *p, const Expr *e) {
    return e->kind == EX_LITERAL && e->lit.type == VT_INT && e->lit.u.i == 0 && e->off < p->lx.len &&
           p->lx.src[e->off] >= '0' && p->lx.src[e->off] <= '9';
}

static Expr *make_binary(Parser *p, OpKind op, Expr *l, Expr *r) {
    if (op == OP_AND && (int_zero(p, l) || int_zero(p, r))) {
        /* SQLite folds `x AND 0` to 0 while parsing (sqlite3ExprAnd), so
         * names in x are never resolved: no error for them */
        Expr *z = new_expr(p, EX_LITERAL, l->off);
        z->lit = v_int(0);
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
        if ((e->rown = row_width(left))) { /* (a, b) IN ((1, 2), (3, 4)) */
            for (int i = 0; i < e->nargs; i++) {
                Expr *xs[2] = {left, e->args[i]};
                if (row_operands(p, xs, 2, e->args[i]->off) < 0) return NULL;
            }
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

/* WHERE (a, b) > (x, y) [AND …]: a >= x holds too (<, <=: a <= x) when
 * the row comparison does, so it is added as a term of its own for index
 * ranges (keyset pages); only a column against a constant first. */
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
        if (e->kind != EX_ROWCMP || e->op < OP_LT || e->a->kind != EX_ROW || e->b->kind != EX_ROW) continue;
        const Expr *c = e->a->args[0], *k = e->b->args[0];
        bool flip = false;
        if (c->kind != EX_COLUMN) {
            const Expr *x = c;
            c = k;
            k = x;
            flip = true;
        }
        if (c->kind != EX_COLUMN || k->kind != EX_LITERAL) continue;
        bool less = e->op == OP_LT || e->op == OP_LE;
        if (flip) less = !less;
        Expr *cc = new_expr(p, EX_COLUMN, c->off), *kk = new_expr(p, EX_LITERAL, k->off);
        *cc = *c;
        *kk = *k;
        Expr *t = make_binary(p, less ? OP_LE : OP_GE, cc, kk);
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
        if (tok_is_kw(&p->tok, "COLLATE")) { /* postfix, tighter than any binary operator */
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

/* Declared type: any words, plus an optional (n) or (n, m). */
const char *parse_type_name(Parser *p) {
    if (p->tok.kind != TK_IDENT && p->tok.kind != TK_QIDENT) return "";
    uint32_t start = p->tok.off, end = start;
    while (is_name(&p->tok) && !is_join_word(&p->tok) && !tok_is_kw(&p->tok, "INDEXED")) {
        if (tok_is_kw(&p->tok, "GENERATED")) { /* (a type's word but before ALWAYS) */
            Lexer ahead = p->lx;
            const Token next = lexer_next(&ahead);
            if (tok_is_kw(&next, "ALWAYS")) break;
        }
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
