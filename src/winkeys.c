/* Sorting the rows of a window by numbers: see winkeys.h. Each term gives
 * every row a number of some bits: integers and reals their own, minus the
 * least one; other values the place of theirs among the term's sorted
 * values (short texts: among the different ones). The numbers of all terms next to each other are the key, one word
 * of 64 bits or, from the right, several, each a stable sort. */
#include "winkeys.h"

#include <stdlib.h>
#include <string.h>

#include "colcache.h"
#include "functions.h"
#include "keysort.h"

typedef struct Codes {
    uint64_t *at; /* per row */
    int bits;
} Codes;

const Value *win_column(const EvalCtx *ctx, const Expr *e, const WinRow *rows, size_t n) {
    if (e->kind != EX_COLUMN || e->depth || e->col < 0 || !rows[0].row) return NULL;
    Value *v = arena_alloc_raw(ctx->arena, sizeof *v * n);
    const int col = e->col;
    for (size_t r = 0; r < n; r++) v[r] = rows[r].row[col];
    return v;
}

static const Value *values_of(EvalCtx *ctx, const Expr *e, const WinRow *rows, size_t n) {
    const Value *column = win_column(ctx, e, rows, n);
    if (column) return column;
    Value *v = arena_alloc_raw(ctx->arena, sizeof *v * n);
    for (size_t r = 0; r < n; r++) {
        win_set(ctx, &rows[r]);
        if (!eval_expr(ctx, e, &v[r])) return NULL;
    }
    return v;
}

static int bits_for(uint64_t most) { return most ? 64 - __builtin_clzll(most) : 0; }

/* Numbers in the order of doubles. */
static uint64_t of_real(double x) {
    uint64_t u;
    if (x == 0) x = 0; /* (-0.0) */
    memcpy(&u, &x, sizeof u);
    return u >> 63 ? ~u : u | 1ull << 63;
}

/* Values that are integers alone, reals alone or both, and NULLs; false:
 * others, or no number is left for the NULLs. */
static bool by_number(const Value *v, size_t n, bool desc, bool nulls_last, Codes *c) {
    enum { EXACT = 53 };
    unsigned types = 0;
    int64_t lo = INT64_MAX, hi = INT64_MIN;
    for (size_t r = 0; r < n; r++) {
        types |= 1u << v[r].type;
        if (v[r].type != VT_INT) continue;
        lo = v[r].u.i < lo ? v[r].u.i : lo;
        hi = v[r].u.i > hi ? v[r].u.i : hi;
    }
    if (types & ~(1u << VT_NULL | 1u << VT_INT | 1u << VT_REAL)) return false;
    const bool ints = types >> VT_INT & 1, reals = types >> VT_REAL & 1;
    if (ints && reals && (lo < -(1LL << EXACT) || hi > 1LL << EXACT)) return false;
    uint64_t least = ints ? (uint64_t)lo : 0, most = ints ? (uint64_t)hi : 0;
    if (reals) {
        least = UINT64_MAX, most = 0;
        for (size_t r = 0; r < n; r++) {
            if (v[r].type == VT_NULL) continue;
            const uint64_t u = of_real(v[r].type == VT_INT ? (double)v[r].u.i : v[r].u.r);
            least = u < least ? u : least;
            most = u > most ? u : most;
        }
    }
    const uint64_t range = most - least;
    if (range >= UINT64_MAX - 1) return false;
    const uint64_t first = !nulls_last && (types >> VT_NULL & 1), null = nulls_last ? range + 1 : 0;
    uint64_t *at = c->at;
    for (size_t r = 0; r < n; r++) {
        const uint64_t u = v[r].type == VT_INT ? (reals ? of_real((double)v[r].u.i) : (uint64_t)v[r].u.i) : v[r].type == VT_REAL ? of_real(v[r].u.r) : 0;
        at[r] = v[r].type == VT_NULL ? null : first + (desc ? most - u : u - least);
    }
    c->bits = bits_for(range + (types >> VT_NULL & 1));
    return true;
}

enum { WORDS_MOST = 4096 /* different texts */, WORD_SLOTS = 4 * WORDS_MOST };
typedef struct WordKey {
    uint64_t a, b; /* TextKey's, which tell all of it */
    uint32_t id;
} WordKey;

static int by_word(const void *x, const void *y) {
    const WordKey *p = x, *q = y;
    return p->a != q->a ? (p->a > q->a) - (p->a < q->a) : (p->b > q->b) - (p->b < q->b);
}

/* Short texts of which there are few different ones (dates, names of kinds),
 * and NULLs: only those are sorted. False: others, or more. */
static bool by_words(EvalCtx *ctx, const Value *v, size_t n, bool desc, bool nulls_last, Codes *c) {
    Arena *a = ctx->arena;
    if (n < ROWS_FROM(256)) return false;
    const ArenaMark was = arena_mark(a);
    uint16_t *slot = arena_alloc(a, sizeof *slot * WORD_SLOTS); /* 1 + its number */
    WordKey *word = arena_alloc_raw(a, sizeof *word * WORDS_MOST);
    uint32_t m = 0;
    bool nulls = false, ok = true;
    for (size_t r = 0; r < n && ok; r++) {
        if (v[r].type == VT_NULL) {
            nulls = true;
            c->at[r] = UINT64_MAX;
            continue;
        }
        const TextKey k = v[r].type == VT_TEXT ? text_key(v[r].u.s, v[r].n) : (TextKey){0};
        size_t s = ((k.a ^ k.b * 0xC2B2AE3D27D4EB4Full) * 0x9E3779B97F4A7C15ull) >> 50;
        while (slot[s] && !(word[slot[s] - 1].a == k.a && word[slot[s] - 1].b == k.b)) s = (s + 1) % WORD_SLOTS;
        ok = k.whole && (slot[s] || m < WORDS_MOST);
        if (!ok) break;
        if (!slot[s]) {
            word[m] = (WordKey){k.a, k.b, m};
            slot[s] = (uint16_t)++m;
        }
        c->at[r] = slot[s] - 1u;
    }
    if (ok) {
        uint32_t *place = arena_alloc_raw(a, sizeof *place * (m + 1));
        qsort(word, m, sizeof *word, by_word);
        for (uint32_t i = 0; i < m; i++) place[word[i].id] = (nulls && !nulls_last) + (desc ? m - 1 - i : i);
        for (size_t r = 0; r < n; r++) c->at[r] = c->at[r] == UINT64_MAX ? (nulls_last ? m : 0) : place[c->at[r]];
        c->bits = bits_for(m + nulls > 0 ? m + nulls - 1 : 0);
    }
    arena_release(a, was);
    return ok;
}

static const Value *one_value(const void *ud, uint32_t at) { return (const Value *)ud + at; }

/* Any values: by sorting them. */
static void by_place(EvalCtx *ctx, const OrderTerm *term, const Value *v, size_t n, Codes *c) {
    OrderTerm one = *term;
    const int coll = expr_collation(term->e);
    KeyAt *a = arena_alloc_raw(ctx->arena, sizeof *a * n);
    for (size_t r = 0; r < n; r++) a[r].at = (uint32_t)r;
    sort_by_terms((KeySort){.vals = one_value, .ud = v}, &one, 1, a, n);
    uint64_t place = 0;
    for (size_t i = 0; i < n; i++) {
        if (i) {
            const Value *x = &v[a[i - 1].at], *y = &v[a[i].at];
            const bool same = x->type == VT_TEXT && y->type == VT_TEXT && x->n == y->n ? memcmp(x->u.s, y->u.s, x->n) == 0 || (coll && value_compare_coll(*x, *y, coll) == 0)
                                                                                     : value_compare_coll(*x, *y, coll) == 0;
            place += !same;
        }
        c->at[a[i].at] = place;
    }
    c->bits = bits_for(place);
}

/* One word of the key: the numbers of some terms. */
typedef struct Word {
    uint64_t *at; /* per row */
    int bits;
    uint64_t part; /* its bits that are PARTITION BY's */
} Word;

/* The terms' numbers in words, the last term's in the lowest bits of the
 * first word. */
static int in_words(const WindowSpec *win, const Codes *codes, int nk, size_t n, Word *w) {
    int nw = 0;
    for (int i = nk; i-- > 0;) {
        const Codes *c = &codes[i];
        if (!c->bits) continue;
        if (!nw || w[nw - 1].bits + c->bits > 64) {
            w[nw++] = (Word){.at = c->at, .bits = c->bits, .part = i < win->npart ? UINT64_MAX : 0};
            continue;
        }
        Word *x = &w[nw - 1];
        const int by = x->bits;
        for (size_t r = 0; r < n; r++) x->at[r] |= c->at[r] << by;
        if (i < win->npart && !x->part) x->part = UINT64_MAX << by;
        x->bits += c->bits;
    }
    return nw;
}

static bool in_order(const KeyAt *a, size_t n) {
    for (size_t i = 1; i < n; i++) {
        if (a[i - 1].p > a[i].p) return false;
    }
    return true;
}

bool win_order(EvalCtx *ctx, const WindowSpec *win, const OrderTerm *terms, const WinRow *rows, size_t n, const uint32_t *before, WinOrder *o) {
    Arena *a = ctx->arena;
    const int nk = win->npart + win->norder;
    const bool range = win->frame == FR_RANGE && win->norder == 1;
    Codes *codes = arena_alloc(a, sizeof *codes * (size_t)(nk + 1));
    Word *w = arena_alloc(a, sizeof *w * (size_t)(nk + 1));
    o->idx = arena_alloc_raw(a, sizeof *o->idx * (n + 1));
    o->edge = arena_alloc(a, n + 1);
    o->by = NULL;
    o->edge[n] = o->edge[0] = WE_PART | WE_PEERS;
    if (!n) return true;
    for (int i = 0; i < nk; i++) {
        const Value *v = values_of(ctx, terms[i].e, rows, n);
        if (!v) return false;
        if (range && i == nk - 1) o->by = v;
        codes[i].at = arena_alloc_raw(a, sizeof *codes[i].at * n);
        const bool last = terms[i].nulls ? terms[i].nulls == 2 : terms[i].desc;
        if (!by_number(v, n, terms[i].desc, last, &codes[i]) && !(!expr_collation(terms[i].e) && by_words(ctx, v, n, terms[i].desc, last, &codes[i]))) by_place(ctx, &terms[i], v, n, &codes[i]);
    }
    const int nw = in_words(win, codes, nk, n, w);
    KeyAt *k = arena_alloc_raw(a, sizeof *k * n);
    for (size_t i = 0; i < n; i++) k[i] = (KeyAt){.at = before[i]};
    for (int x = 0; x < nw; x++) {
        for (size_t i = 0; i < n; i++) k[i].p = w[x].at[k[i].at];
        if (!in_order(k, n)) key_sort_by_p(k, n);
    }
    for (size_t i = 0; i < n; i++) o->idx[i] = k[i].at;
    for (int x = 0; x < nw; x++) {
        const bool here = x == nw - 1; /* (its numbers are in k still) */
        uint64_t was = w[x].at[o->idx[0]];
        for (size_t i = 1; i < n; i++) {
            const uint64_t now = here ? k[i].p : w[x].at[o->idx[i]], other = now ^ was;
            o->edge[i] |= (uint8_t)((other != 0) * WE_PEERS | ((other & w[x].part) != 0) * WE_PART);
            was = now;
        }
    }
    return true;
}
