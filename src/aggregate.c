#include "aggregate.h"
#include "catalog.h"
#include "util.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

static bool name_is(const Expr *e, const char *n) {
    return ascii_casecmp_n(e->name, strlen(e->name), n, strlen(n)) == 0;
}

AggKind aggregate_kind(const Expr *e) {
    if (e->kind != EX_FUNC) return AGG_NONE;
    if (name_is(e, "count")) return e->star_arg || e->nargs == 0 ? AGG_COUNT_STAR : AGG_COUNT;
    if (name_is(e, "sum")) return AGG_SUM;
    if (name_is(e, "total")) return AGG_TOTAL;
    if (name_is(e, "avg")) return AGG_AVG;
    if (name_is(e, "min") && e->nargs == 1) return AGG_MIN;
    if (name_is(e, "max") && e->nargs == 1) return AGG_MAX;
    if (name_is(e, "group_concat")) return AGG_GROUP_CONCAT;
    return AGG_NONE;
}

/* Same bytes for values DISTINCT treats as equal (1 and 1.0). */
static void value_key(StrBuf *sb, Value v) {
    sb_clear(sb);
    if (v.type == VT_REAL && v.u.r >= -9223372036854775808.0 && v.u.r < 9223372036854775808.0 &&
        (double)(int64_t)v.u.r == v.u.r) {
        v = v_int((int64_t)v.u.r);
    }
    sb_putc(sb, (char)('0' + v.type));
    if (v.type == VT_INT) sb_append(sb, (const char *)&v.u.i, 8);
    else if (v.type == VT_REAL) sb_append(sb, (const char *)&v.u.r, 8);
    else if (v.type == VT_TEXT || v.type == VT_BLOB) sb_append(sb, v.u.s, v.n);
    else if (v.type == VT_VECTOR) sb_append(sb, (const char *)v.u.v, (size_t)v.n * sizeof(float));
}

bool agg_step(AggState *st, AggKind kind, const Expr *call, EvalCtx *ctx) {
    if (kind == AGG_COUNT_STAR) {
        st->count++;
        return true;
    }
    if (call->nargs < 1) {
        return db_error(ctx->err, "wrong_argument_count", call->off,
                        "wrong number of arguments to function %s()", call->name);
    }
    Value v;
    if (!eval_expr(ctx, call->args[0], &v)) return false;
    if (kind == AGG_MIN || kind == AGG_MAX) st->hit = st->count == 0;
    if (v.type == VT_NULL) return true;
    if (call->distinct) {
        if (!st->seen) {
            st->seen = xmalloc(sizeof(HashMap));
            hm_init(st->seen, false);
        }
        StrBuf k;
        sb_init(&k);
        value_key(&k, v);
        bool dup = hm_get(st->seen, k.buf, k.len, NULL);
        if (!dup) hm_put(st->seen, k.buf, k.len, NULL);
        sb_free(&k);
        if (dup) return true;
    }
    st->count++;
    switch (kind) {
    case AGG_SUM:
    case AGG_TOTAL:
    case AGG_AVG: {
        Value n = value_to_numeric(v);
        /* SQLite: an input that is not an INTEGER after NUMERIC affinity
         * ('a', '7x', 2.0) makes the sum a REAL ('3' still counts as 3). */
        if ((v.type == VT_TEXT || v.type == VT_BLOB) && apply_affinity(ctx->arena, v, AFF_NUMERIC).type != VT_INT) {
            st->real = true;
        }
        if (n.type == VT_INT && !st->real && !st->overflow) {
            if (__builtin_add_overflow(st->isum, n.u.i, &st->isum)) st->overflow = true;
        }
        if (n.type == VT_REAL) st->real = true;
        st->rsum += n.type == VT_INT ? (double)n.u.i : n.u.r;
        break;
    }
    case AGG_MIN:
    case AGG_MAX: {
        int c = st->count == 1 ? 0 : value_compare(v, st->best);
        if (st->count == 1 || (kind == AGG_MIN ? c < 0 : c > 0)) {
            st->best = v;
            st->hit = true;
        }
        break;
    }
    case AGG_GROUP_CONCAT: {
        Value t = value_to_text(ctx->arena, v);
        Value sep = v_text(",", 1);
        if (call->nargs > 1) {
            if (!eval_expr(ctx, call->args[1], &sep)) return false;
            sep = sep.type == VT_NULL ? v_text("", 0) : value_to_text(ctx->arena, sep);
        }
        size_t need = st->len + (st->count > 1 ? sep.n : 0) + t.n + 1;
        if (need > st->cap) {
            size_t nc = st->cap ? st->cap * 2 : 64;
            while (nc < need) nc *= 2;
            st->buf = arena_realloc(ctx->arena, st->buf, st->len, nc);
            st->cap = nc;
        }
        if (st->count > 1 && sep.n) {
            memcpy(st->buf + st->len, sep.u.s, sep.n);
            st->len += sep.n;
        }
        if (t.n) memcpy(st->buf + st->len, t.u.s, t.n);
        st->len += t.n;
        break;
    }
    default: break;
    }
    return true;
}

bool agg_final(AggState *st, AggKind kind, const Expr *call, EvalCtx *ctx, Value *out) {
    switch (kind) {
    case AGG_COUNT:
    case AGG_COUNT_STAR: *out = v_int(st->count); return true;
    case AGG_SUM:
        if (!st->count) *out = v_null();
        else if (st->real) *out = v_real(st->rsum);
        else if (st->overflow) return db_error(ctx->err, "internal_error", call->off, "integer overflow");
        else *out = v_int(st->isum);
        return true;
    case AGG_TOTAL: *out = v_real(st->rsum); return true;
    case AGG_AVG:
        *out = st->count ? v_real(st->rsum / (double)st->count) : v_null();
        return true;
    case AGG_MIN:
    case AGG_MAX: *out = st->count ? st->best : v_null(); return true;
    case AGG_GROUP_CONCAT:
        *out = st->count ? v_text(st->buf ? st->buf : "", (uint32_t)st->len) : v_null();
        return true;
    default: break;
    }
    *out = v_null();
    return true;
}

void agg_free(AggState *st) {
    if (st->seen) {
        hm_free(st->seen);
        free(st->seen);
        st->seen = NULL;
    }
}
