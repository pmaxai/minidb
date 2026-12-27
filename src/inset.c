/* Sets of values: see inset.h. */
#include "inset.h"

#include <string.h>

/* A value of an IN set, or tested against one: SQLite keeps the set's with
 * the comparison's affinity. */
static Value in_value(EvalCtx *ctx, const Expr *left, const Expr *col, Value v) {
    const int aff = in_affinity(expr_affinity_of(left), expr_affinity_of(col));
    if (is_numeric_aff(aff)) return v.type == VT_TEXT ? apply_affinity(ctx->arena, v, AFF_NUMERIC) : v;
    return aff == AFF_TEXT ? apply_affinity(ctx->arena, v, AFF_TEXT) : v;
}

uint64_t mix64(uint64_t h) {
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdULL;
    h ^= h >> 33;
    h *= 0xc4ceb9fe1a85ec53ULL;
    return h ^ (h >> 33);
}

uint64_t value_hash(Value v) {
    if (v.type == VT_REAL && v.u.r >= -9223372036854775808.0 && v.u.r < 9223372036854775808.0 &&
        (double)(int64_t)v.u.r == v.u.r) {
        v = v_int((int64_t)v.u.r);
    }
    switch (v.type) {
    case VT_INT: return mix64((uint64_t)v.u.i ^ 0x1234567ULL);
    case VT_REAL: {
        uint64_t b;
        memcpy(&b, &v.u.r, sizeof b);
        return mix64(b ^ 0x7654321ULL);
    }
    case VT_TEXT:
    case VT_BLOB: {
        uint64_t h = 1469598103934665603ULL ^ (uint64_t)v.type;
        for (uint32_t i = 0; i < v.n; i++) h = (h ^ (uint8_t)v.u.s[i]) * 1099511628211ULL;
        return mix64(h);
    }
    default: return 0;
    }
}

bool equal_hash(EvalCtx *ctx, const Expr *left, const Expr *right, Value v, int coll, uint64_t *h) {
    if (v.type == VT_NULL) return false;
    v = in_value(ctx, left, right, v);
    *h = value_hash(value_coll_key(ctx->arena, v, coll));
    return true;
}

void *in_set_room(EvalCtx *ctx, struct InCache *c, int i, size_t n) {
    if (c->room_a != ctx->arena) c->nroom[0] = c->nroom[1] = 0;
    c->room_a = ctx->arena;
    if (n > c->nroom[i]) {
        c->room[i] = arena_alloc_raw(ctx->arena, n);
        c->nroom[i] = n;
    }
    return c->room[i];
}

/* Numbers from lo to lo + span at most: a bit each (they are not many
 * times as many as there are values). */
static bool as_bits(EvalCtx *ctx, struct InCache *c, const Expr *left, const Expr *col, const Value *vals, size_t n) {
    if (n < 16 || in_affinity(expr_affinity_of(left), expr_affinity_of(col)) == AFF_TEXT) return false;
    int64_t lo = INT64_MAX, hi = INT64_MIN;
    bool null = false, other = false;
    for (size_t i = 0; i < n && !other; i++) {
        if (vals[i].type == VT_INT) {
            const int64_t v = vals[i].u.i;
            lo = v < lo ? v : lo;
            hi = v > hi ? v : hi;
        } else {
            null |= vals[i].type == VT_NULL;
            other = vals[i].type != VT_NULL;
        }
    }
    if (other || lo > hi) return false;
    const uint64_t span = (uint64_t)hi - (uint64_t)lo;
    if (span / 64 > n) return false;
    const size_t bytes = sizeof *c->bits * (size_t)(span / 64 + 1);
    c->bits = memset(in_set_room(ctx, c, 0, bytes), 0, bytes);
    c->lo = lo;
    c->span = span;
    c->has_null = null;
    for (size_t i = 0; i < n; i++) {
        const uint64_t at = (uint64_t)vals[i].u.i - (uint64_t)lo;
        if (vals[i].type == VT_INT) c->bits[at / 64] |= (uint64_t)1 << (at % 64);
    }
    return c->built = true;
}

void in_set_build(EvalCtx *ctx, struct InCache *c, const Expr *left, const Expr *col, const Value *vals, size_t n, int coll) {
    c->bits = NULL;
    if (as_bits(ctx, c, left, col, vals, n)) return;
    size_t cap = 16;
    while (cap < n * 2) cap *= 2;
    c->mask = cap - 1;
    c->slots = in_set_room(ctx, c, 0, sizeof *c->slots * cap);
    for (size_t i = 0; i < cap; i++) c->slots[i] = -1;
    c->keys = in_set_room(ctx, c, 1, sizeof *c->keys * (n + 1));
    c->has_null = false;
    for (size_t i = 0; i < n; i++) {
        Value k = in_value(ctx, left, col, vals[i]);
        k = value_coll_key(ctx->arena, k, coll); /* (texts equal under the collation are the same key) */
        c->keys[i] = k;
        if (k.type == VT_NULL) {
            c->has_null = true;
            continue;
        }
        size_t s = value_hash(k) & c->mask;
        while (c->slots[s] >= 0 && value_compare(c->keys[c->slots[s]], k) != 0) s = (s + 1) & c->mask;
        c->slots[s] = (int64_t)i; /* (each value once: a column of few values would make long chains) */
    }
    c->built = true;
}

/* 1 found, 0 not (NULL if the set holds a NULL); a is not NULL. */
Value in_set_probe(EvalCtx *ctx, const struct InCache *c, const Expr *left, const Expr *col, Value a, int coll) {
    a = in_value(ctx, left, col, a);
    if (c->bits) {
        int64_t v = a.u.i;
        bool may = a.type == VT_INT;
        if (a.type == VT_REAL && a.u.r >= -9223372036854775808.0 && a.u.r < 9223372036854775808.0) v = (int64_t)a.u.r, may = (double)v == a.u.r;
        const uint64_t at = (uint64_t)v - (uint64_t)c->lo;
        if (may && at <= c->span && c->bits[at / 64] >> (at % 64) & 1) return v_int(1);
        return c->has_null ? v_null() : v_int(0);
    }
    a = value_coll_key(ctx->arena, a, coll);
    for (size_t s = value_hash(a) & c->mask; c->slots[s] >= 0; s = (s + 1) & c->mask) {
        Value r = op_binary(ctx, OP_EQ, a, c->keys[c->slots[s]]);
        if (r.type == VT_INT && r.u.i) return v_int(1);
    }
    return c->has_null ? v_null() : v_int(0);
}

int in_select_coll(const Expr *e) {
    const Expr *r0 = e->sub ? e->sub->res0 : NULL;
    return r0 ? compare_collation(e->a, r0) : e->coll;
}

struct InCache *in_set_new(EvalCtx *ctx, const Expr *left, const Expr *col, const Value *vals, size_t n, int coll) {
    struct InCache *c = arena_alloc(ctx->arena, sizeof *c);
    in_set_build(ctx, c, left, col, vals, n, coll);
    return c;
}

bool in_set_has(EvalCtx *ctx, const struct InCache *c, const Expr *left, const Expr *col, Value a, int coll) {
    Value r = in_set_probe(ctx, c, left, col, a, coll);
    return r.type == VT_INT && r.u.i;
}
