/* The hash table of an inner join level that no index can look up (hashjoin.h). */
#include "hashjoin.h"
#include "functions.h"

#include <string.h>

/* An operator tree over columns, constants and functions that give the
 * same value for the same row. */
static bool steady(const Expr *e) {
    if (!e || e->konst) return true;
    switch (e->kind) {
    case EX_COLUMN: case EX_LITERAL: case EX_BINARY: case EX_UNARY: case EX_CAST: case EX_COLLATE: break;
    case EX_FUNC:
        if (!e->fdef || e->fdef->nondet || e->win) return false;
        break;
    default: return false;
    }
    if (e->sub || !steady(e->a) || !steady(e->b) || !steady(e->c)) return false;
    for (int i = 0; i < e->nargs; i++) {
        if (!steady(e->args[i])) return false;
    }
    return true;
}

bool join_hash_usable(const Expr *own, const Expr *key) { return !own->konst && steady(own) && steady(key); }

enum { KEYS_MOST = 6 };

typedef struct HashKey {
    const Expr *own, *key;
    int coll;
    bool nulls; /* own IS key: NULLs are equal, too */
} HashKey;

struct JoinHash {
    HashKey at[KEYS_MOST];
    int n;
    int rounds;             /* begun without the table */
    bool built, unusable;
    size_t mask;
    uint32_t *start;        /* bucket b: pos[start[b] .. start[b + 1]), ascending */
    uint32_t *pos;
    const uint32_t *order;  /* … or in the order of this list (NULL: table order) */
};

JoinHash *join_hash_new(Arena *a, const Expr *own, const Expr *key, int coll, bool nulls) {
    JoinHash *h = arena_alloc(a, sizeof *h);
    h->at[h->n++] = (HashKey){own, key, coll, nulls};
    return h;
}

void join_hash_also(JoinHash *h, const Expr *own, const Expr *key, int coll, bool nulls) {
    for (int i = 0; i < h->n; i++) {
        if (h->at[i].own == own && h->at[i].key == key) return;
    }
    if (h->n < KEYS_MOST) h->at[h->n++] = (HashKey){own, key, coll, nulls};
}

int join_hash_keys(const JoinHash *h) { return h->n; }

const Expr *join_hash_own(const JoinHash *h, int i) { return h->at[i].own; }

void join_hash_ordered(JoinHash *h, const uint32_t *order) { h->order = order; }

/* x: also v's hash; false: it is equal to nothing. */
static bool key_hash(EvalCtx *ctx, const HashKey *q, Value v, uint64_t *x) {
    uint64_t one = 0x9e3779b97f4a7c15u;
    if (!equal_hash(ctx, q->own, q->key, v, q->coll, &one) && !q->nulls) return false;
    *x = (*x << 7 | *x >> 57) * 0x9e3779b97f4a7c15u ^ one;
    return true;
}

/* The bucket of row r of level k (cols: the columns that its keys are, -1:
 * none); UINT32_MAX: it is equal to nothing; *ok false: an error. */
static uint32_t bucket_of(Scan *sc, int k, const JoinHash *h, const int *cols, const Row *r, bool *ok) {
    uint64_t x = 0;
    bool filled = false;
    for (int i = 0; i < h->n; i++) {
        Value v;
        if (cols[i] >= 0) {
            v = cols[i] == sc->sl->src[k].t->ncols ? v_int(r->rowid) : r->vals[cols[i]];
        } else {
            if (!filled) scan_fill(sc, k, r);
            filled = true;
            if (!(*ok = eval_quiet(sc->ctx, h->at[i].own, &v))) return UINT32_MAX;
        }
        if (!key_hash(sc->ctx, &h->at[i], v, &x)) return UINT32_MAX;
    }
    return (uint32_t)(x & h->mask);
}

/* Two passes over the hashes: the buckets' sizes, then their rows. */
static bool build(Scan *sc, int k, JoinHash *h) {
    const Source *s = &sc->sl->src[k];
    const Table *t = s->t;
    EvalCtx *ctx = sc->ctx;
    const size_t n = t->rows.len;
    size_t cap = 16;
    while (cap < n) cap *= 2;
    if (n >= UINT32_MAX) return false;
    h->mask = cap - 1;
    uint32_t *at = arena_alloc_raw(ctx->arena, sizeof *at * (n + 1)); /* each row's bucket (UINT32_MAX: NULL, equal to nothing) */
    h->start = arena_alloc(ctx->arena, sizeof *h->start * (cap + 1));
    h->pos = arena_alloc_raw(ctx->arena, sizeof *h->pos * (n + 1));
    int cols[KEYS_MOST];
    for (int i = 0; i < h->n; i++) cols[i] = h->at[i].own->kind == EX_COLUMN ? access_level_col(sc->sl, k, h->at[i].own) : -1;
    Arena tmp; /* (texts made by conversions) */
    arena_init(&tmp, 1 << 16);
    Arena *arena = ctx->arena;
    bool ok = true;
    for (size_t i = 0; i < n && ok; i++) {
        if (i + 16 < n) __builtin_prefetch(t->rows.items[i + 16]);
        eval_borrow(ctx, &tmp);
        at[i] = bucket_of(sc, k, h, cols, t->rows.items[i], &ok);
        ctx->arena = arena;
        if (at[i] != UINT32_MAX) h->start[at[i] + 1]++;
        if ((i & 1023) == 1023) arena_reset(&tmp);
    }
    arena_free(&tmp);
    if (!ok) return false;
    for (size_t b = 0; b < cap; b++) h->start[b + 1] += h->start[b];
    for (size_t x = n; x-- > 0;) { /* (from the back: start[b + 1] walks down to the bucket's first) */
        const size_t i = h->order ? h->order[x] : x;
        if (at[i] != UINT32_MAX) h->pos[--h->start[at[i] + 1]] = (uint32_t)i;
    }
    memmove(h->start, h->start + 1, sizeof *h->start * cap); /* start[b + 1] is bucket b's begin now */
    h->start[cap] = 0;
    size_t total = 0;
    for (size_t i = 0; i < n; i++) total += at[i] != UINT32_MAX;
    h->start[cap] = (uint32_t)total;
    return true;
}

bool join_hash_rows(Scan *sc, int k, JoinHash *h, const uint32_t **pos, size_t *n) {
    if (h->unusable) return false;
    if (!h->built) {
        if (h->rounds++ == 0) return false; /* (one round: a scan costs no more) */
        if (!build(sc, k, h)) {
            h->unusable = true;
            return false;
        }
        h->built = true;
    }
    uint64_t x = 0;
    *n = 0;
    for (int i = 0; i < h->n; i++) {
        Value v;
        if (!eval_quiet(sc->ctx, h->at[i].key, &v)) return false; /* ON / WHERE reports it */
        if (!key_hash(sc->ctx, &h->at[i], v, &x)) return true;
    }
    const size_t b = x & h->mask;
    *pos = h->pos + h->start[b];
    *n = h->start[b + 1] - h->start[b];
    return true;
}
