#include "colset.h"
#include "exec_int.h"
#include "select_int.h"
#include "textset.h"

#include <stdlib.h>

enum { LOOKUPS = 16 /* integers read into a set in the time of a lookup */, TEXTS = 4 /* … texts */, NEAR = 64 /* bits per value */ };
static const uint64_t SPAN_MOST = 1u << 27;

/* The ends of the values at the n positions pos (NULL: the first n). */
static void ends_of(ColSet *s, const ColView *v, const uint32_t *pos, size_t n) {
    int64_t least = INT64_MAX, most = INT64_MIN;
    uint8_t others = 0, texts = 0;
    size_t nulls = 0;
    for (size_t x = 0; x < n; x++) {
        const size_t i = pos ? pos[x] : x;
        const uint8_t k = v->kind[i];
        const int64_t a = v->iv[i];
        others |= k > 1 && k != 4;
        texts |= k == 4;
        nulls += k == 0;
        least = k == 1 && a < least ? a : least;
        most = k == 1 && a > most ? a : most;
    }
    *s = (ColSet){.other = others || (texts && least <= most), .null = nulls > 0, .none = !n, .ends = {least, most}};
    if (least > most) s->ends[0] = 0, s->ends[1] = -1;
    else if ((uint64_t)most - (uint64_t)least >= SPAN_MOST || (uint64_t)most - (uint64_t)least > (uint64_t)n * NEAR + 65536) s->other = true;
}

static size_t words(const ColSet *s) { return s->ends[1] < s->ends[0] ? 1 : (size_t)(((uint64_t)s->ends[1] - (uint64_t)s->ends[0]) / 64 + 1); }

static void bits_of(ColSet *s, const ColView *v, const uint32_t *pos, size_t n) {
    const uint64_t least = (uint64_t)s->ends[0];
    for (size_t x = 0; x < n; x++) {
        const size_t i = pos ? pos[x] : x;
        const uint64_t at = v->kind[i] ? (uint64_t)v->iv[i] - least : 0;
        s->bits[at / 64] |= (uint64_t)(v->kind[i] != 0) << (at % 64);
    }
}

/* The values themselves (bits in keep, NULL: on the heap, as texts always). */
static void fill(ColSet *s, const ColCache *c, const ColView *v, const uint32_t *pos, size_t n, Arena *keep) {
    if (s->other) return;
    bool texts = false;
    for (size_t x = 0; x < n && !texts && s->ends[1] < s->ends[0]; x++) texts = v->kind[pos ? pos[x] : x] == 4;
    if (texts) {
        s->held = textset_new(c, pos, n);
        s->other = !s->held;
        s->n = s->held ? s->held->n : 0;
        return;
    }
    s->bits = keep ? arena_alloc(keep, sizeof *s->bits * words(s)) : xcalloc(words(s), sizeof *s->bits);
    bits_of(s, v, pos, n);
    for (size_t i = 0; i < words(s); i++) s->n += (size_t)__builtin_popcountll(s->bits[i]);
}

/* The set of all rows, kept. */
static const ColSet *whole(Table *t, int col, bool pays) {
    ColCache *c = cc_get(t, col);
    if (!c) return NULL;
    cache_build_lock(c->cs);
    ColSet *s = c->set;
    ColView v;
    if (!(s && s->at == t->version + 1) && (pays ? colcache_view(t, col, &v) : colcache_view_cheap(t, col, 1, &v))) {
        colset_free(s);
        s = c->set = xcalloc(1, sizeof *s);
        ends_of(s, &v, NULL, v.n);
        s->at = t->version + 1;
        fill(s, c, &v, NULL, v.n, NULL);
    }
    if (s && s->at != t->version + 1) s = NULL;
    cache_build_unlock(c->cs);
    return s;
}

/* … of the rows that pass `rest`. */
static const ColSet *some(EvalCtx *ctx, Select *sub, Table *t, int col, const Expr *rest) {
    enum { TERMS = 8 };
    if (sub->colset && sub->colset->at == t->version + 1) return sub->colset;
    Arena *a = ctx->arena, *keep = eval_kept(ctx);
    Source src = {.t = t};
    const SourceList one = {.src = &src, .n = 1, .width = t->ncols + 1};
    EvalCtx own = *ctx;
    NumTerm nt[TERMS];
    bool all;
    ColView v;
    own.scope = &one;
    own.sel = NULL;
    const int n = colcache_terms(&own, rest, t, t->rows.len, nt, TERMS, &all);
    if (!all || !colcache_view(t, col, &v)) return NULL;
    uint32_t *pos = arena_alloc_raw(a, sizeof *pos * (v.n + 1));
    size_t m = colcache_filter(t, nt, n, 0, v.n, false, pos);
    if (m == (size_t)-1 || !colcache_settle(&own, (Expr *)rest, t, pos, &m)) return NULL;
    ColSet *s = sub->colset = arena_alloc(keep, sizeof *s);
    ends_of(s, &v, pos, m);
    s->at = t->version + 1;
    fill(s, cc_get(t, col), &v, pos, m, keep);
    if (s->held) { /* (goes with the statement) */
        SubHeap *h = arena_alloc(keep, sizeof *h);
        keymap_init(&h->keys);
        h->held = s->held;
        vec_push(&((Db *)ctx->db)->sub_groups, h);
    }
    return s;
}

bool colset_list(EvalCtx *ctx, Select *sub, Table *t, int col, const Expr *rest, size_t rows, TreeList *l) {
    const bool pays = rows * (t->cols[col].aff == AFF_TEXT ? TEXTS : LOOKUPS) >= t->rows.len;
    const ColSet *s = !rest ? whole(t, col, pays) : pays ? some(ctx, sub, t, col, rest) : NULL;
    if (!s || s->other) return false;
    const bool any = s->ends[1] >= s->ends[0];
    *l = (TreeList){.nint = any ? 2 : 0, .ints = s->ends, .bits = any ? s->bits : NULL, .null = s->null, .none = s->none, .set = true, .held = s->held};
    return true;
}

bool colset_may(const EvalCtx *ctx, const Select *sub, const Table *t) {
    const Db *db = ctx->db;
    return t && !table_cold(t) && !t->gen && !t->auto_index && t != db->changing && !db->plan && !db->dry && !sub->from[0].on;
}

const Expr *colset_in(EvalCtx *ctx, const Expr *w, Table **t) {
    const Select *s = w->sub;
    if (!s || w->coll || w->rown || (!s->ran && !check_unrun(ctx, (Expr *)w)) || s->correlated || s->cached) return NULL;
    if (s->compound || s->next || s->nfrom != 1 || s->ngroup || s->having || s->nwin || s->limit || s->offset || s->nctes || s->ncols != 1 || !s->res0 || in_select_coll(w)) return NULL;
    *t = sub_table(ctx, s, 0);
    return s->res0->kind == EX_COLUMN && !s->res0->depth && colset_may(ctx, s, *t) ? s->res0 : NULL;
}

bool colset_alike(int a, int b) { return (a >= AFF_NUMERIC && b >= AFF_NUMERIC) || (a == AFF_TEXT && b == AFF_TEXT); }

bool colset_over(EvalCtx *ctx, const Expr *w, size_t max) {
    Table *t;
    const Expr *in = colset_in(ctx, w, &t);
    if (!in || w->sub->where || !colset_alike(in->aff, expr_affinity_of(w->a)) || (in->col < 0 && t->ipk < 0)) return false;
    const ColSet *s = whole(t, in->col < 0 ? t->ipk : in->col, t->rows.len > max);
    return s && !s->other && s->n > max;
}

Value *colset_values(EvalCtx *ctx, const Expr *w, size_t *n) {
    enum { LEAST = ROWS_FROM(1024) };
    Table *t;
    const Expr *in = colset_in(ctx, w, &t);
    if (!in || t->rows.len < LEAST || in->aff < AFF_NUMERIC || (in->col < 0 && t->ipk < 0)) return NULL;
    const int col = in->col < 0 ? t->ipk : in->col;
    const ColSet *s = !w->sub->where ? whole(t, col, true) : some(ctx, w->sub, t, col, w->sub->where);
    if (!s || s->other || s->held) return NULL;
    size_t m = s->null;
    for (size_t i = 0; i < words(s) && s->ends[1] >= s->ends[0]; i++) m += (size_t)__builtin_popcountll(s->bits[i]);
    Value *v = arena_alloc_raw(ctx->arena, sizeof *v * (m + 1));
    *n = 0;
    for (size_t i = 0; i < words(s) && s->ends[1] >= s->ends[0]; i++) {
        for (uint64_t left = s->bits[i]; left; left &= left - 1) v[(*n)++] = v_int((int64_t)((uint64_t)s->ends[0] + i * 64 + (uint64_t)__builtin_ctzll(left)));
    }
    if (s->null) v[(*n)++] = v_null();
    return v;
}

void colset_free(ColSet *s) {
    if (s) free(s->bits), textset_free(s->held);
    free(s);
}
