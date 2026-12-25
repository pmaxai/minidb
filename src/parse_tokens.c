/* The parser's steps through the tokens: names, literals, parameters, types,
 * and what is said about a token that does not fit. */
#include "parse_int.h"
#include "parser.h"
#include "util.h"

#include <stdio.h>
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

void too_deep(Parser *p) {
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
Expr *fin(Parser *p, Expr *e) {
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

bool blob_literal(Parser *p, const Token *t, Value *out) {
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
Token no_separators(Parser *p, Token t) {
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

bool integer_literal(const Token *t, Value *out) {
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
Value float_literal(const Token *t) {
    double r = 0;
    parse_double(t->p, t->n, &r);
    return v_real(r);
}

/* The token is 9223372036854775808 (leading zeros allowed, as SQLite). */
bool is_two_pow63(const Token *t) {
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
