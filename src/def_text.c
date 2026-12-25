/* See def_text.h. */
#include "def_text.h"

#include <stdlib.h>
#include <string.h>

#include "lexer.h"
#include "parse_int.h"

/* Does the token spell name (quotes removed, ASCII case ignored)? */
static bool spells(const Token *t, const char *name) {
    const size_t n = strlen(name);
    if (t->kind == TK_IDENT) return ascii_casecmp_n(t->p, t->n, name, n) == 0;
    if (t->kind != TK_QIDENT || t->n < 2) return false;
    const char q = t->p[0] == '[' ? ']' : t->p[0];
    size_t k = 0;
    for (uint32_t i = 1; i + 1 < t->n; i++, k++) {
        if (k >= n || ascii_casecmp_n(t->p + i, 1, name + k, 1) != 0) return false;
        if (t->p[i] == q && q != ']' && i + 2 < t->n && t->p[i + 1] == q) i++;
    }
    return k == n;
}

static NamePlace place_of(const Token *t) { return (NamePlace){t->off, t->n, t->kind != TK_IDENT}; }

static Lexer lexer_at(const char *text, uint32_t at) {
    Lexer lx;
    lexer_init(&lx, text, strlen(text));
    lx.pos = at;
    return lx;
}

NamePlace name_place(const char *text, uint32_t at) {
    Lexer lx = lexer_at(text, at);
    const Token t = lexer_next(&lx);
    return place_of(&t);
}

/* NULL, CURRENT_DATE, IN …: never a column, though one may be called so (then
 * it stands in quotes). */
static bool only_keyword(const Token *t) {
    return t->kind == TK_IDENT && (is_reserved_word(t) || tok_is_kw(t, "CURRENT_DATE") || tok_is_kw(t, "CURRENT_TIME") || tok_is_kw(t, "CURRENT_TIMESTAMP"));
}

void expr_names(const char *text, uint32_t from, uint32_t to, const char *name, bool table, NamePlaces *out) {
    Lexer lx = lexer_at(text, from);
    Token prev = {0}, t = lexer_next(&lx);
    while (t.kind != TK_EOF && t.kind != TK_ERROR && t.off < to) {
        const Token next = lexer_next(&lx);
        const bool of = tok_is_op(&next, "."), call = t.kind == TK_IDENT && tok_is_op(&next, "(");
        /* (COLLATE's and CAST … AS's names are others) */
        if (of == table && !call && !tok_is_kw(&prev, "COLLATE") && !tok_is_kw(&prev, "AS") && spells(&t, name) && !only_keyword(&t)) vec_push(out, place_of(&t));
        prev = t, t = next;
    }
}

static int by_place(const void *a, const void *b) {
    const NamePlace *x = a, *y = b;
    return (x->at > y->at) - (x->at < y->at);
}

char *text_renamed(const char *text, NamePlaces *places, const NewName *to) {
    if (places->len > 1) qsort(places->items, places->len, sizeof *places->items, by_place);
    StrBuf sb;
    sb_init(&sb);
    uint32_t done = 0;
    for (size_t i = 0; i < places->len; i++) {
        const NamePlace *p = &places->items[i];
        if (p->at < done) continue; /* (found twice) */
        sb_append(&sb, text + done, p->at - done);
        sb_new_name(&sb, to, p->quoted);
        done = p->at + p->n;
        if (text[done] == '"' && sb.buf[sb.len - 1] == '"') sb_putc(&sb, ' ');
    }
    sb_puts(&sb, text + done);
    vec_free(places);
    return sb_take(&sb);
}

char *expr_text_renamed(const char *text, const char *old, bool table, const NewName *to) {
    NamePlaces p = {0};
    expr_names(text, 0, UINT32_MAX, old, table, &p);
    return text_renamed(text, &p, to);
}

char *index_text_renamed(const char *text, const char *old, bool table, const NewName *to) {
    NamePlaces p = {0};
    Lexer lx = lexer_at(text, 0);
    Token t = lexer_next(&lx);
    while (t.kind != TK_EOF && t.kind != TK_ERROR && !tok_is_kw(&t, "ON")) t = lexer_next(&lx);
    t = lexer_next(&lx);
    if (table) vec_push(&p, place_of(&t));
    expr_names(text, t.off + t.n, UINT32_MAX, old, table, &p);
    return text_renamed(text, &p, to);
}
