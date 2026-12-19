/* FTS5 query strings → FqNode trees (grammar in fts_query.h). */
#include "fts_query.h"

#include <stdio.h>
#include <string.h>

#include "strbuf.h"
#include "util.h"

#define MAX_DEPTH 500

typedef enum {
    QT_EOF, QT_WORD, QT_LP, QT_RP, QT_LCP, QT_RCP, QT_COLON, QT_COMMA, QT_PLUS, QT_STAR, QT_MINUS,
    QT_CARET, QT_AND, QT_OR, QT_NOT,
} QKind;

typedef struct QTok {
    QKind k;
    const char *raw;   /* as written (for errors and NEAR) */
    size_t nraw;
    const char *text;  /* QT_WORD: the word, quotes removed */
    size_t n;
    bool bare;
} QTok;

typedef struct QP {
    Arena *a;
    QTok *toks;
    size_t ntoks, pos;
    const Table *t;
    uint32_t off;
    DbError *err;
    int depth;
    bool failed;
} QP;

static bool is_bare(unsigned char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' ||
           c == 0x1a || c >= 0x80;
}

static void *qerror(QP *p, const char *expected) {
    if (p->failed) return NULL;
    p->failed = true;
    const QTok *t = &p->toks[p->pos];
    int n = t->nraw > 40 ? 40 : (int)t->nraw;
    db_error(p->err, "syntax_error", p->off, "fts5: syntax error near \"%.*s\"", n, t->raw);
    if (t->k == QT_EOF) {
        db_error_hint(p->err, "expected %s, found the end of the query", expected);
    } else {
        db_error_hint(p->err, "expected %s, found '%.*s'", expected, n, t->raw);
    }
    return NULL;
}

static bool lex(QP *p, const char *q, size_t len) {
    VEC(QTok) v = {0};
    size_t i = 0;
    for (;;) {
        while (i < len && (q[i] == ' ' || q[i] == '\t' || q[i] == '\n' || q[i] == '\r' || q[i] == '\f' ||
                           q[i] == '\v')) {
            i++;
        }
        QTok t = {.raw = q + i, .nraw = 1};
        if (i >= len) {
            t.k = QT_EOF;
            t.nraw = 0;
            t.raw = "";
            vec_push(&v, t);
            break;
        }
        char c = q[i];
        static const char ops[] = "(){}:,+*-^";
        static const QKind opk[] = {QT_LP, QT_RP, QT_LCP, QT_RCP, QT_COLON, QT_COMMA, QT_PLUS, QT_STAR,
                                    QT_MINUS, QT_CARET};
        const char *o = c ? strchr(ops, c) : NULL;
        if (o) {
            t.k = opk[o - ops];
            i++;
        } else if (c == '"') {
            char *buf = arena_alloc_raw(p->a, len - i + 1);
            size_t n = 0, j = i + 1;
            for (;;) {
                if (j >= len) {
                    vec_free(&v);
                    db_error(p->err, "syntax_error", p->off, "fts5: unterminated string in the query");
                    db_error_hint(p->err, "expected a closing \", found the end of the query");
                    return false;
                }
                if (q[j] == '"') {
                    if (j + 1 < len && q[j + 1] == '"') {
                        buf[n++] = '"';
                        j += 2;
                        continue;
                    }
                    j++;
                    break;
                }
                buf[n++] = q[j++];
            }
            buf[n] = 0;
            t.k = QT_WORD;
            t.text = buf;
            t.n = n;
            t.nraw = j - i;
            i = j;
        } else if (is_bare((unsigned char)c)) {
            size_t j = i;
            while (j < len && is_bare((unsigned char)q[j])) j++;
            t.k = QT_WORD;
            t.text = q + i;
            t.n = t.nraw = j - i;
            t.bare = true;
            if (t.n == 3 && memcmp(t.text, "AND", 3) == 0) t.k = QT_AND;
            else if (t.n == 2 && memcmp(t.text, "OR", 2) == 0) t.k = QT_OR;
            else if (t.n == 3 && memcmp(t.text, "NOT", 3) == 0) t.k = QT_NOT;
            i = j;
        } else {
            vec_push(&v, t);
            p->toks = v.items;
            p->ntoks = v.len;
            p->pos = v.len - 1;
            qerror(p, "a word, \"phrase\" or operator");
            vec_free(&v);
            p->toks = NULL;
            return false;
        }
        vec_push(&v, t);
    }
    /* copy into the arena so the tree may point at the tokens */
    p->toks = arena_alloc_raw(p->a, sizeof(QTok) * v.len);
    memcpy(p->toks, v.items, sizeof(QTok) * v.len);
    p->ntoks = v.len;
    vec_free(&v);
    return true;
}

static QKind peek(QP *p, size_t ahead) {
    size_t i = p->pos + ahead;
    return i < p->ntoks ? p->toks[i].k : QT_EOF;
}

static bool is_near_kw(const QP *p, size_t i) {
    const QTok *t = &p->toks[i];
    return t->k == QT_WORD && t->bare && t->n == 4 && memcmp(t->text, "NEAR", 4) == 0 && i + 1 < p->ntoks &&
           p->toks[i + 1].k == QT_LP;
}

/* Index after the colset starting at token i, or 0 if none starts there. */
static size_t colset_end(const QP *p, size_t i) {
    if (p->toks[i].k == QT_MINUS) i++;
    if (p->toks[i].k == QT_WORD) return i + 1;
    if (p->toks[i].k != QT_LCP) return 0;
    i++;
    while (p->toks[i].k == QT_WORD) i++;
    return p->toks[i].k == QT_RCP ? i + 1 : 0;
}

/* A colset followed by ':' at the current token? (end set to after ':') */
static bool colset_here(const QP *p, size_t *end) {
    size_t e = colset_end(p, p->pos);
    if (!e || p->toks[e].k != QT_COLON) return false;
    *end = e + 1;
    return true;
}

static int find_col(const Table *t, const char *s, size_t n) {
    for (int c = 0; c < t->ncols; c++) {
        if (ascii_casecmp_n(t->cols[c].name, strlen(t->cols[c].name), s, n) == 0) return c;
    }
    return -1;
}

static bool *parse_colset(QP *p) {
    int nc = p->t->ncols;
    bool neg = false;
    if (peek(p, 0) == QT_MINUS) {
        neg = true;
        p->pos++;
    }
    bool *cols = arena_alloc(p->a, (size_t)nc + 1);
    bool brace = peek(p, 0) == QT_LCP;
    if (brace) p->pos++;
    do {
        const QTok *w = &p->toks[p->pos];
        if (w->k != QT_WORD) return qerror(p, "a column name");
        int c = find_col(p->t, w->text, w->n);
        if (c < 0) {
            p->failed = true;
            char *name = arena_strndup(p->a, w->text, w->n);
            db_error(p->err, "no_such_column", p->off, "no such column: %s", name);
            NameHint h;
            name_hint_init(&h, name);
            for (int k = 0; k < nc; k++) name_hint_add(&h, p->t->cols[k].name);
            name_hint_set(&h, p->err, "columns of the fts5 table");
            return NULL;
        }
        cols[c] = true;
        p->pos++;
    } while (brace && peek(p, 0) == QT_WORD);
    if (brace) p->pos++; /* '}' (checked by colset_end) */
    if (neg) for (int c = 0; c < nc; c++) cols[c] = !cols[c];
    p->pos++; /* ':' */
    return cols;
}

static void apply_cols(QP *p, FqNode *n, const bool *cols) {
    if (n->kind != FQ_PHRASE) {
        apply_cols(p, n->l, cols);
        apply_cols(p, n->r, cols);
        return;
    }
    int nc = p->t->ncols;
    if (!n->cols) {
        n->cols = arena_alloc(p->a, (size_t)nc + 1);
        memcpy(n->cols, cols, (size_t)nc);
    } else {
        for (int c = 0; c < nc; c++) n->cols[c] = n->cols[c] && cols[c];
    }
}

typedef struct TermVec {
    VEC(FqTerm) v;
    Arena *a;
} TermVec;

static int add_term(void *ctx, const char *tok, size_t len, size_t start, size_t end) {
    (void)start;
    (void)end;
    TermVec *tv = ctx;
    FqTerm t = {.text = arena_strndup(tv->a, tok, len), .len = len};
    vec_push(&tv->v, t);
    return 0;
}

/* word [*] (+ word [*])* */
static bool parse_phrase(QP *p, FqPhrase *ph) {
    memset(ph, 0, sizeof *ph);
    TermVec tv = {.a = p->a};
    for (;;) {
        const QTok *w = &p->toks[p->pos];
        if (w->k != QT_WORD) {
            vec_free(&tv.v);
            qerror(p, "a word or \"phrase\"");
            return false;
        }
        size_t before = tv.v.len;
        fts_tokenize(p->t->fts->tok, w->text, w->n, &tv, add_term);
        p->pos++;
        if (peek(p, 0) == QT_STAR) {
            if (tv.v.len > before) tv.v.items[tv.v.len - 1].prefix = true;
            p->pos++;
        }
        if (peek(p, 0) != QT_PLUS) break;
        p->pos++;
    }
    ph->nterms = (int)tv.v.len;
    ph->terms = arena_alloc(p->a, sizeof(FqTerm) * (tv.v.len + 1));
    if (tv.v.len) memcpy(ph->terms, tv.v.items, sizeof(FqTerm) * tv.v.len);
    vec_free(&tv.v);
    return true;
}

static FqNode *new_node(QP *p, FqKind k) {
    FqNode *n = arena_alloc(p->a, sizeof(FqNode));
    n->kind = k;
    n->near = -1;
    return n;
}

static FqNode *join2(QP *p, FqKind k, FqNode *l, FqNode *r) {
    FqNode *b = new_node(p, k);
    b->l = l;
    b->r = r;
    return b;
}

/* Up to this many operands of one operator nest to the left as written
 * ((a OR b) OR c); longer chains are built as balanced trees, so the
 * matching code, which recurses over the tree, stays shallow (a query of
 * 50000 ORs overflowed the stack). */
#define CHAIN_FLAT 64

static FqNode *chain_and_or(QP *p, FqKind k, FqNode **items, size_t n) {
    if (n <= CHAIN_FLAT) {
        FqNode *t = items[0];
        for (size_t i = 1; i < n; i++) t = join2(p, k, t, items[i]);
        return t;
    }
    return join2(p, k, chain_and_or(p, k, items, n / 2), chain_and_or(p, k, items + n / 2, n - n / 2));
}

/* items[0] op items[1] op …, left-associative. AND and OR are
 * associative; a NOT b NOT c NOT … is a NOT (b OR c OR …). Phrases keep
 * their order from left to right either way. */
static FqNode *chain(QP *p, FqKind k, FqNode **items, size_t n) {
    if (k != FQ_NOT || n <= CHAIN_FLAT) return chain_and_or(p, k, items, n);
    return join2(p, FQ_NOT, items[0], chain_and_or(p, FQ_OR, items + 1, n - 1));
}

/* [^] phrase | NEAR ( phrase+ [, N] ) */
static FqNode *parse_near(QP *p) {
    FqNode *n = new_node(p, FQ_PHRASE);
    if (is_near_kw(p, p->pos)) {
        p->pos += 2;
        VEC(FqPhrase) v = {0};
        while (peek(p, 0) == QT_WORD) {
            FqPhrase ph;
            if (!parse_phrase(p, &ph)) {
                vec_free(&v);
                return NULL;
            }
            /* as SQLite: empty phrases drop out unless all are empty */
            if (v.len && ph.nterms == 0) continue;
            if (v.len && v.items[v.len - 1].nterms == 0) v.len--;
            vec_push(&v, ph);
        }
        if (v.len == 0) return qerror(p, "a phrase inside NEAR(…)");
        n->nphrases = (int)v.len;
        n->phrases = arena_alloc(p->a, sizeof(FqPhrase) * v.len);
        memcpy(n->phrases, v.items, sizeof(FqPhrase) * v.len);
        vec_free(&v);
        n->near = 10;
        if (peek(p, 0) == QT_COMMA) {
            p->pos++;
            const QTok *w = &p->toks[p->pos];
            bool digits = w->k == QT_WORD && w->n > 0;
            for (size_t i = 0; digits && i < w->n; i++) digits = w->text[i] >= '0' && w->text[i] <= '9';
            if (!digits) return qerror(p, "an integer distance in NEAR(…, N)");
            long d = 0;
            for (size_t i = 0; i < w->n && d < 1000000000; i++) d = d * 10 + (w->text[i] - '0');
            n->near = (int)d;
            p->pos++;
        }
        if (peek(p, 0) != QT_RP) return qerror(p, "')' closing NEAR(");
        p->pos++;
        return n;
    }
    if (peek(p, 0) == QT_CARET) {
        n->caret = true;
        p->pos++;
    }
    n->nphrases = 1;
    n->phrases = arena_alloc(p->a, sizeof(FqPhrase));
    if (!parse_phrase(p, n->phrases)) return NULL;
    return n;
}

/* Can a cnear (implicit AND operand) start here? */
static bool cnear_starts(QP *p) {
    QKind k = peek(p, 0);
    if (k != QT_WORD && k != QT_CARET && k != QT_MINUS && k != QT_LCP) return false;
    size_t e;
    if (colset_here(p, &e)) return p->toks[e].k != QT_LP;
    return k == QT_WORD || k == QT_CARET;
}

static FqNode *parse_cnear(QP *p) {
    size_t e;
    bool *cols = NULL;
    if (colset_here(p, &e) && !(cols = parse_colset(p))) return NULL;
    FqNode *n = parse_near(p);
    if (n && cols) apply_cols(p, n, cols);
    return n;
}

static FqNode *parse_or(QP *p);

/* A phrase node with an empty phrase: matches nothing (SQLite's EOF). */
static bool is_empty(const FqNode *n) {
    if (n->kind != FQ_PHRASE) return false;
    for (int i = 0; i < n->nphrases; i++) {
        if (n->phrases[i].nterms == 0) return true;
    }
    return false;
}

static FqNode *parse_prim(QP *p) {
    if (++p->depth > MAX_DEPTH) {
        p->failed = true;
        db_error(p->err, "too_complex", p->off, "fts5 query nested too deeply");
        db_error_hint(p->err, "at most %d nested brackets in a MATCH query", MAX_DEPTH);
        return NULL;
    }
    FqNode *n = NULL;
    size_t e;
    if (peek(p, 0) == QT_LP || (colset_here(p, &e) && p->toks[e].k == QT_LP)) {
        bool *cols = NULL;
        if (peek(p, 0) != QT_LP && !(cols = parse_colset(p))) return NULL;
        p->pos++; /* '(' */
        n = parse_or(p);
        if (!n) return NULL;
        if (peek(p, 0) != QT_RP) return qerror(p, "')'");
        p->pos++;
        if (cols) apply_cols(p, n, cols);
    } else {
        if (!cnear_starts(p)) return qerror(p, "a word, \"phrase\", column filter or '('");
        /* implicit AND: as SQLite, an operand that can match nothing (an
         * empty phrase) drops out, unless every operand is one */
        VEC(FqNode *) list = {0};
        while (cnear_starts(p) || list.len == 0) {
            FqNode *r = parse_cnear(p);
            if (!r) {
                vec_free(&list);
                return NULL;
            }
            if (list.len && is_empty(r)) continue;
            if (list.len && is_empty(list.items[list.len - 1])) list.len--;
            vec_push(&list, r);
        }
        n = chain(p, FQ_AND, list.items, list.len);
        vec_free(&list);
    }
    p->depth--;
    return n;
}

static FqNode *parse_bin(QP *p, int level) {
    static const QKind ops[] = {QT_OR, QT_AND, QT_NOT};
    static const FqKind kinds[] = {FQ_OR, FQ_AND, FQ_NOT};
    FqNode *n = level == 2 ? parse_prim(p) : parse_bin(p, level + 1);
    if (!n || peek(p, 0) != ops[level]) return n;
    VEC(FqNode *) list = {0};
    vec_push(&list, n);
    while (peek(p, 0) == ops[level]) {
        p->pos++;
        FqNode *r = level == 2 ? parse_prim(p) : parse_bin(p, level + 1);
        if (!r) {
            vec_free(&list);
            return NULL;
        }
        vec_push(&list, r);
    }
    n = chain(p, kinds[level], list.items, list.len);
    vec_free(&list);
    return n;
}

static FqNode *parse_or(QP *p) { return parse_bin(p, 0); }

FqNode *fts_query_parse(Arena *a, const char *q, size_t len, const Table *t, uint32_t off, DbError *err) {
    QP p = {.a = a, .t = t, .off = off, .err = err};
    if (!lex(&p, q, len)) return NULL;
    FqNode *n = parse_or(&p);
    if (n && peek(&p, 0) != QT_EOF) return qerror(&p, "AND, OR, NOT or the end of the query");
    return n;
}

static void dump(const FqNode *n, const Table *t, StrBuf *o) {
    if (n->kind != FQ_PHRASE) {
        static const char *names[] = {"", "AND", "OR", "NOT"};
        sb_printf(o, "(%s ", names[n->kind]);
        dump(n->l, t, o);
        sb_putc(o, ' ');
        dump(n->r, t, o);
        sb_putc(o, ')');
        return;
    }
    if (n->cols) {
        sb_putc(o, '{');
        bool first = true;
        for (int c = 0; c < t->ncols; c++) {
            if (!n->cols[c]) continue;
            sb_printf(o, "%s%s", first ? "" : " ", t->cols[c].name);
            first = false;
        }
        sb_putc(o, '}');
    }
    if (n->caret) sb_putc(o, '^');
    if (n->near >= 0) sb_puts(o, "NEAR(");
    for (int i = 0; i < n->nphrases; i++) {
        const FqPhrase *ph = &n->phrases[i];
        sb_printf(o, "%s\"", i ? " " : "");
        for (int j = 0; j < ph->nterms; j++) {
            sb_printf(o, "%s%.*s%s", j ? " " : "", (int)ph->terms[j].len, ph->terms[j].text,
                      ph->terms[j].prefix ? "*" : "");
        }
        sb_putc(o, '"');
    }
    if (n->near >= 0) sb_printf(o, ", %d)", n->near);
}

void fts_query_dump(const FqNode *n, const Table *t, char *buf, size_t cap) {
    StrBuf o;
    sb_init(&o);
    if (n) dump(n, t, &o);
    if (cap) {
        size_t k = o.len < cap - 1 ? o.len : cap - 1;
        memcpy(buf, sb_cstr(&o), k);
        buf[k] = 0;
    }
    sb_free(&o);
}

FqNode *fts_query_restrict(Arena *a, const FqNode *n, int ncols, int col) {
    if (!n) return NULL;
    FqNode *c = arena_alloc(a, sizeof *c);
    *c = *n;
    if (n->kind == FQ_PHRASE) {
        c->cols = arena_alloc(a, sizeof(bool) * (size_t)(ncols + 1));
        for (int i = 0; i < ncols; i++) c->cols[i] = i == col && (!n->cols || n->cols[i]);
        return c;
    }
    c->l = fts_query_restrict(a, n->l, ncols, col);
    c->r = fts_query_restrict(a, n->r, ncols, col);
    return c;
}
