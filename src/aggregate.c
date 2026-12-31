#include "aggregate.h"
#include "func_json.h"
#include "catalog.h"
#include "exec_int.h"
#include "util.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

static bool name_is(const Expr *e, const char *n) {
    return ascii_casecmp_n(e->name, strlen(e->name), n, strlen(n)) == 0;
}

AggKind aggregate_kind(const Expr *e) {
    if (e->kind != EX_FUNC) return AGG_NONE;
    switch (e->name[0] | 32) { /* (asked in every run of a subquery) */
    case 'a': return name_is(e, "avg") ? AGG_AVG : AGG_NONE;
    case 'c': return !name_is(e, "count") ? AGG_NONE : e->star_arg || e->nargs == 0 ? AGG_COUNT_STAR : AGG_COUNT;
    case 'g': return name_is(e, "group_concat") ? AGG_GROUP_CONCAT : AGG_NONE;
    case 'j':
        if (name_is(e, "json_group_array") || name_is(e, "jsonb_group_array")) return AGG_JSON_ARRAY;
        return name_is(e, "json_group_object") || name_is(e, "jsonb_group_object") ? AGG_JSON_OBJECT : AGG_NONE;
    case 'm':
        if (name_is(e, "median")) return AGG_PERCENTILE;
        return e->nargs != 1 ? AGG_NONE : name_is(e, "min") ? AGG_MIN : name_is(e, "max") ? AGG_MAX : AGG_NONE;
    case 'p': return name_is(e, "percentile") || name_is(e, "percentile_cont") || name_is(e, "percentile_disc") ? AGG_PERCENTILE : AGG_NONE;
    case 's': return name_is(e, "sum") ? AGG_SUM : name_is(e, "string_agg") ? AGG_GROUP_CONCAT : AGG_NONE;
    case 't': return name_is(e, "total") ? AGG_TOTAL : AGG_NONE;
    default: return AGG_NONE;
    }
}

bool agg_check_args(const Expr *e, AggKind kind, DbError *err) {
    int lo = 1, hi = 1;
    const char *takes = "1 argument";
    if (kind == AGG_COUNT || kind == AGG_COUNT_STAR) {
        lo = 0;
        takes = "one argument or *";
    } else if (kind == AGG_GROUP_CONCAT && name_is(e, "string_agg")) {
        lo = hi = 2;
        takes = "2 arguments: the value and the separator";
    } else if (kind == AGG_GROUP_CONCAT) {
        hi = 2;
        takes = "1 or 2 arguments: the value and an optional separator";
    } else if (kind == AGG_JSON_OBJECT) {
        lo = hi = 2;
        takes = "2 arguments: the label and the value";
    }
    if (kind == AGG_PERCENTILE && !name_is(e, "median")) {
        lo = hi = 2;
        takes = "2 arguments: the value and the fraction";
    }
    bool star_ok = kind == AGG_COUNT_STAR;
    const int n = e->nargs - e->agg_filter;
    if (n < lo || n > hi || (e->star_arg && !star_ok)) {
        db_error(err, "wrong_argument_count", e->off, "wrong number of arguments to function %s()", e->name);
        db_error_hint(err, "%s() takes %s", e->name, takes);
        return false;
    }
    if (e->distinct && n != 1) {
        db_error(err, "wrong_argument_count", e->off, "DISTINCT aggregates must have exactly one argument");
        db_error_hint(err, "%s(DISTINCT x) takes one argument; drop DISTINCT to pass a separator", e->name);
        return false;
    }
    return true;
}

/* The first few values that DISTINCT has seen (a group has rarely more):
 * looked through one by one, before there is a set. */
enum { FEW_SEEN = 16 };
typedef struct FewSeen {
    int n, cap;
    Value v[]; /* integers and texts (their collation's keys) */
} FewSeen;

struct AggMore {
    char *buf;        /* group_concat, json_group_* (statement arena) */
    size_t len, cap;
    HashMap *seen;    /* DISTINCT (values that are neither of the following) */
    FewSeen *few;     /* … the integers and texts while they are few (statement arena), */
    bool many;        /* … which they are no more: */
    IntSet *iseen;    /* DISTINCT integers (and reals holding one) */
    BytesSet *tseen;  /* DISTINCT texts (their bytes stay in rows / the statement arena) */
    /* f(x ORDER BY k, …): inputs kept (statement arena) as entries of
     * 2 + nagg_order values (x, separator, keys) and fed in key order by
     * agg_final; not for count/min/max, whose result has no order */
    Value *ord;
    size_t nord, ord_cap;
    /* median and percentiles: the inputs, sorted by agg_final */
    double *nums, fraction; /* (of 1) */
    size_t nnums, nums_cap;
};

static struct AggMore *more_of(AggState *st, EvalCtx *ctx) {
    if (!st->more) st->more = arena_alloc(ctx->arena, sizeof *st->more);
    return st->more;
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

/* One row of median(x) and percentile…(x, fraction), as SQLite's
 * percentile.c: the fraction is looked at first, also for a NULL. */
static bool percentile_step(AggState *st, const Expr *call, EvalCtx *ctx, Value v) {
    struct AggMore *mo = more_of(st, ctx);
    double f = 0.5;
    if (call->nargs > 1) {
        const double most = name_is(call, "percentile") ? 100 : 1;
        Value x;
        if (!eval_expr(ctx, call->args[1], &x)) return false;
        if (x.type == VT_TEXT) x = apply_affinity(ctx->arena, x, AFF_NUMERIC);
        f = x.type == VT_INT ? (double)x.u.i : x.type == VT_REAL ? x.u.r : -1;
        if (!(f >= 0 && f <= most)) {
            db_error(ctx->err, "syntax_error", call->args[1]->off, "the fraction argument to %s() is not between 0.0 and %.1f", call->name, most);
            db_error_hint(ctx->err, "percentile(x, 50) is percentile_cont(x, 0.5) and median(x)");
            return false;
        }
        f /= most;
        if (mo->nums_cap && fabs(f - mo->fraction) > 0.001) {
            return db_error(ctx->err, "syntax_error", call->args[1]->off, "the fraction argument to %s() is not the same for all input rows", call->name);
        }
    }
    if (!mo->nums_cap) {
        mo->fraction = f;
        mo->nums_cap = 16;
        mo->nums = arena_alloc_raw(ctx->arena, sizeof(double) * mo->nums_cap);
    }
    if (v.type == VT_NULL) return true;
    if (v.type != VT_INT && v.type != VT_REAL) return db_error(ctx->err, "syntax_error", call->off, "input to %s() is not numeric", call->name);
    const double x = v.type == VT_INT ? (double)v.u.i : v.u.r;
    if (isinf(x)) return db_error(ctx->err, "syntax_error", call->off, "Inf input to %s()", call->name);
    if (mo->nnums == mo->nums_cap) {
        mo->nums = arena_realloc(ctx->arena, mo->nums, sizeof(double) * mo->nums_cap, sizeof(double) * mo->nums_cap * 2);
        mo->nums_cap *= 2;
    }
    mo->nums[mo->nnums++] = x;
    return true;
}

static int by_size(const void *a, const void *b) {
    const double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

/* The value that is at place k (< n) when a is sorted; it goes there, with no
 * greater ones before it and no smaller ones behind. */
static double at_place(double *a, size_t n, size_t k) {
    size_t lo = 0, hi = n - 1;
    for (int rounds = 0; hi - lo > 16; rounds++) {
        if (rounds == 80) { /* (an unlucky order) */
            qsort(a + lo, hi - lo + 1, sizeof *a, by_size);
            return a[k];
        }
        const double x = a[lo], y = a[lo + (hi - lo) / 2], z = a[hi];
        const double mid = x < y ? (y < z ? y : x < z ? z : x) : (x < z ? x : y < z ? z : y);
        size_t i = lo, j = hi;
        while (i <= j) {
            while (a[i] < mid) i++;
            while (a[j] > mid) j--;
            if (i > j) break;
            const double t = a[i];
            a[i++] = a[j];
            a[j] = t;
            if (!j) break;
            j--;
        }
        if (k <= j) hi = j;
        else if (k >= i) lo = i;
        else return a[k];
    }
    qsort(a + lo, hi - lo + 1, sizeof *a, by_size);
    return a[k];
}

static Value percentile_value(struct AggMore *mo, const Expr *call) {
    if (!mo || !mo->nnums) return v_null();
    const size_t last = mo->nnums - 1;
    const double at = mo->fraction * (double)last;
    const size_t i = (size_t)at;
    const double lo = at_place(mo->nums, mo->nnums, i);
    if (name_is(call, "percentile_disc")) return v_real(lo);
    double hi = lo;
    if ((double)i != at && i < last) {
        hi = mo->nums[i + 1];
        for (size_t j = i + 2; j <= last; j++) hi = mo->nums[j] < hi ? mo->nums[j] : hi;
    }
    return v_real(lo + (hi - lo) * (at - (double)i));
}

/* The separator of group_concat(x, sep) for this row (',' by default). */
static bool concat_sep(const Expr *call, EvalCtx *ctx, Value *sep) {
    *sep = v_text(",", 1);
    if (call->nargs < 2) return true;
    if (!eval_expr(ctx, call->args[1], sep)) return false;
    *sep = sep->type == VT_NULL ? v_text("", 0) : value_to_text(ctx->arena, *sep);
    return true;
}

static bool agg_add(AggState *st, AggKind kind, const Expr *call, Value v, Value sep, EvalCtx *ctx);

/* f(x ORDER BY k…): keeps x, the separator and the keys for agg_final. */
static bool agg_keep(AggState *st, AggKind kind, const Expr *call, EvalCtx *ctx, Value v) {
    size_t w = 2 + (size_t)call->nagg_order;
    struct AggMore *mo = more_of(st, ctx);
    if (mo->nord == mo->ord_cap) {
        size_t nc = mo->ord_cap ? mo->ord_cap * 2 : 16;
        mo->ord = arena_realloc(ctx->arena, mo->ord, mo->ord_cap * w * sizeof(Value), nc * w * sizeof(Value));
        mo->ord_cap = nc;
    }
    Value *e = mo->ord + mo->nord * w;
    e[0] = v;
    e[1] = v_null();
    if (kind == AGG_GROUP_CONCAT && !concat_sep(call, ctx, &e[1])) return false;
    if (kind == AGG_JSON_OBJECT && !eval_expr(ctx, call->args[1], &e[1])) return false;
    for (int i = 0; i < call->nagg_order; i++) {
        if (!eval_expr(ctx, call->agg_order[i].e, &e[2 + i])) return false;
    }
    mo->nord++;
    return true;
}

static inline bool step_value(AggState *st, AggKind kind, const Expr *call, EvalCtx *ctx, Value v);

/* The common steps without step_value's checks (same results as
 * step_value → agg_add / sum_step); false: not handled, nothing done. */
static inline bool fast_step(AggState *st, AggKind kind, const Expr *call, Value v) {
    if (call->distinct) return false;
    switch (kind) {
    case AGG_SUM:
    case AGG_TOTAL:
    case AGG_AVG:
        if (call->nagg_order) return false;
        if (v.type == VT_NULL) return true;
        if (v.type == VT_INT) {
            int64_t x;
            if (st->approx || __builtin_add_overflow(st->isum, v.u.i, &x)) return false;
            st->isum = x;
            st->count++;
            return true;
        }
        if (v.type == VT_REAL && st->approx) {
            st->count++;
            st->overflow = false;
            agg_kbn_step(st, v.u.r);
            return true;
        }
        return false;
    case AGG_COUNT:
        st->count += v.type != VT_NULL;
        return true;
    case AGG_MIN:
    case AGG_MAX: {
        st->hit = st->count == 0;
        if (v.type == VT_NULL) return true;
        st->count++;
        int c = st->count == 1                                ? 0
                : v.type == VT_INT && st->best.type == VT_INT ? (v.u.i > st->best.u.i) - (v.u.i < st->best.u.i)
                                                              : value_compare_coll(v, st->best, expr_collation(call->args[0]));
        if (st->count == 1 || (kind == AGG_MIN ? c < 0 : c > 0)) {
            st->best = v;
            st->hit = true;
        }
        return true;
    }
    default: return false;
    }
}

bool agg_step(AggState *st, AggKind kind, const Expr *call, EvalCtx *ctx) {
    if (kind == AGG_COUNT_STAR) {
        st->count++;
        return true;
    }
    if (call->nargs < 1 && !agg_check_args(call, kind, ctx->err)) return false; /* bind checked the rest */
    Value v;
    const Expr *a = call->args[0];
    if (a->agg_filter && (kind == AGG_MIN || kind == AGG_MAX)) { /* (a NULL can be the row for bare columns, one that FILTER leaves out not) */
        bool counts;
        if (!eval_test(ctx, a->args[0], false, &counts)) return false;
        if (!counts) {
            st->hit = false;
            return true;
        }
        a = a->args[1];
    }
    if (a->kind == EX_COLUMN && a->depth == 0 && a->col >= 0 && ctx->row) v = ctx->row[a->col]; /* (as eval_expr) */
    else if (!eval_expr(ctx, a, &v)) return false;
    if (fast_step(st, kind, call, v)) return true;
    return step_value(st, kind, call, ctx, v);
}

bool agg_step_value(AggState *st, AggKind kind, const Expr *call, EvalCtx *ctx, Value v) {
    if (fast_step(st, kind, call, v)) return true;
    return step_value(st, kind, call, ctx, v);
}

bool agg_merge(AggState *st, AggKind kind, const AggState *from) {
    if (!from->count) return true;
    if (!st->count) {
        *st = *from;
        return true;
    }
    int64_t x;
    switch (kind) {
    case AGG_COUNT_STAR:
    case AGG_COUNT: break;
    case AGG_SUM:
    case AGG_TOTAL:
    case AGG_AVG:
        if (st->approx || from->approx || __builtin_add_overflow(st->isum, from->isum, &x)) return false;
        st->isum = x;
        break;
    case AGG_MIN:
    case AGG_MAX: {
        const int c = value_compare_coll(from->best, st->best, st->coll);
        if (kind == AGG_MIN ? c < 0 : c > 0) st->best = from->best;
        break;
    }
    default: return false;
    }
    st->count += from->count;
    return true;
}

/* v, an integer or a text, into its set: false if it was there. */
static bool seen_add(struct AggMore *mo, Value v) {
    if (v.type == VT_INT) {
        if (!mo->iseen) mo->iseen = xcalloc(1, sizeof(IntSet));
        return intset_add(mo->iseen, v.u.i);
    }
    if (!mo->tseen) mo->tseen = xcalloc(1, sizeof(BytesSet));
    return bytesset_add(mo->tseen, v.u.s, v.n);
}

/* Was v there? It is now. */
static bool among_few(struct AggMore *mo, Arena *a, Value v) {
    FewSeen *f = mo->few;
    const int n = f ? f->n : 0;
    for (int i = 0; i < n; i++) {
        const Value *x = &f->v[i];
        if (x->type == v.type && (v.type == VT_INT ? x->u.i == v.u.i : x->n == v.n && (!v.n || memcmp(x->u.s, v.u.s, v.n) == 0))) return true;
    }
    if (n == FEW_SEEN) {
        for (int i = 0; i < n; i++) seen_add(mo, f->v[i]);
        mo->many = true;
        return !seen_add(mo, v);
    }
    if (!f || n == f->cap) {
        const int cap = n ? n * 4 : 1;
        FewSeen *more = arena_alloc_raw(a, sizeof *more + sizeof(Value) * (size_t)cap);
        more->cap = cap;
        for (int i = 0; i < n; i++) more->v[i] = f->v[i];
        mo->few = f = more;
    }
    f->v[n] = v;
    f->n = n + 1;
    return false;
}

/* DISTINCT: has a value equal to v been stepped already? Keeps the first
 * row of each value in input order, before any ORDER BY sorting (as
 * SQLite). */
static inline __attribute__((always_inline)) bool seen_before(AggState *st, const Expr *call, EvalCtx *ctx, Value v) {
    int64_t ik;
    struct AggMore *mo = more_of(st, ctx);
    const bool number = intset_key(v.type == VT_INT, v.u.i, v.type == VT_REAL, v.u.r, &ik);
    if (number || v.type == VT_TEXT) {
        v = number ? v_int(ik) : value_coll_key(ctx->arena, v, expr_collation(call->args[0])); /* (NOCASE: 'A' = 'a') */
        return mo->many ? !seen_add(mo, v) : among_few(mo, ctx->arena, v);
    }
    if (!mo->seen) {
        mo->seen = xmalloc(sizeof(HashMap));
        hm_init(mo->seen, false);
    }
    StrBuf k;
    sb_init(&k);
    value_key(&k, v);
    bool dup = hm_get(mo->seen, k.buf, k.len, NULL);
    if (!dup) hm_put(mo->seen, k.buf, k.len, NULL);
    sb_free(&k);
    return dup;
}

static inline bool step_value(AggState *st, AggKind kind, const Expr *call, EvalCtx *ctx, Value v) {
    if (call->nargs) st->coll = expr_collation(call->args[0]);
    if (kind == AGG_JSON_ARRAY || kind == AGG_JSON_OBJECT) { /* NULLs count: [1,null] (one with DISTINCT) */
        bool counts = true; /* FILTER (WHERE c): rows where c is not true add nothing */
        if (call->agg_filter && !eval_test(ctx, call->args[call->nargs - 1], false, &counts)) return false;
        if (!counts) return true;
        if (call->distinct && seen_before(st, call, ctx, v)) return true;
        if (call->nagg_order) return agg_keep(st, kind, call, ctx, v);
        Value val = v_null();
        if (kind == AGG_JSON_OBJECT && !eval_expr(ctx, call->args[1], &val)) return false;
        return agg_add(st, kind, call, v, val, ctx);
    }
    if (kind == AGG_PERCENTILE) return (v.type != VT_NULL && call->distinct && seen_before(st, call, ctx, v)) || percentile_step(st, call, ctx, v);
    if (kind == AGG_MIN || kind == AGG_MAX) st->hit = st->count == 0;
    if (v.type == VT_NULL) return true;
    if (call->distinct && seen_before(st, call, ctx, v)) return true;
    bool ordered = call->nagg_order && kind != AGG_COUNT && kind != AGG_MIN && kind != AGG_MAX;
    if (ordered) return agg_keep(st, kind, call, ctx, v);
    Value sep = v_null();
    if (kind == AGG_GROUP_CONCAT && !concat_sep(call, ctx, &sep)) return false;
    return agg_add(st, kind, call, v, sep, ctx);
}

/* outer: also one of an enclosing query (aggouter.c). */
static const Expr *find_call(const Expr *e, bool outer) {
    if (!e) return NULL;
    if (e->kind == EX_FUNC && !e->win && aggregate_kind(e) != AGG_NONE) return e->agg_out && !outer ? NULL : e;
    if (e->kind == EX_FUNC && e->win) return NULL;
    const Expr *f = find_call(e->a, outer);
    if (!f) f = find_call(e->b, outer);
    if (!f) f = find_call(e->c, outer);
    for (int i = 0; !f && i < e->nargs; i++) f = find_call(e->args[i], outer);
    return f;
}

const Expr *agg_find(const Expr *e) { return find_call(e, false); }

bool agg_check_where(const Select *s, const Expr *where, DbError *err) {
    if (!where) return true;
    bool grouped = s && s->ngroup;
    for (int i = 0; s && i < s->ncols && !grouped; i++) grouped = agg_find(s->cols[i].e) != NULL;
    const Expr *a = find_call(where, !grouped); /* (SQLite: only an aggregate query's WHERE takes those of an outer one) */
    if (!a) return true;
    return db_error(err, "misuse_of_aggregate", a->off, "misuse of aggregate function %s()", a->name);
}

/* SQLite's kahanBabuskaNeumaierStepInt64 / …Init (func.c); the step
 * itself is agg_kbn_step (aggregate.h). */

static void kbn_step_int(AggState *st, int64_t i) {
    if (i <= -4503599627370496LL || i >= 4503599627370496LL) {
        int64_t sm = i % 16384;
        agg_kbn_step(st, (double)(i - sm));
        agg_kbn_step(st, (double)sm);
    } else {
        agg_kbn_step(st, (double)i);
    }
}

static void kbn_init(AggState *st, int64_t i) {
    if (i <= -4503599627370496LL || i >= 4503599627370496LL) {
        int64_t sm = i % 16384;
        st->rsum = (double)(i - sm);
        st->rerr = (double)sm;
    } else {
        st->rsum = (double)i;
        st->rerr = 0.0;
    }
}

/* SQLite's sumStep for one input: n is its numeric value, is_int whether
 * SQLite sees an INTEGER. */
static void sum_step(AggState *st, bool is_int, Value n) {
    double r = n.type == VT_INT ? (double)n.u.i : n.type == VT_REAL ? n.u.r : 0.0;
    if (!st->approx) {
        if (!is_int) {
            kbn_init(st, st->isum);
            st->approx = true;
            agg_kbn_step(st, r);
        } else {
            int64_t x;
            if (!__builtin_add_overflow(st->isum, n.u.i, &x)) {
                st->isum = x;
                return;
            }
            st->overflow = true;
            kbn_init(st, st->isum);
            st->approx = true;
            kbn_step_int(st, n.u.i);
        }
    } else if (is_int) {
        kbn_step_int(st, n.u.i);
    } else {
        st->overflow = false;
        agg_kbn_step(st, r);
    }
}

/* The KBN sum (SQLite leaves out an error term that overflowed). */
static double sum_value(const AggState *st) {
    if (!st->approx) return (double)st->isum;
    return isfinite(st->rerr) ? st->rsum + st->rerr : st->rsum;
}

/* One non-NULL, non-duplicate input. */
static bool agg_add(AggState *st, AggKind kind, const Expr *call, Value v, Value sep, EvalCtx *ctx) {
    st->count++;
    switch (kind) {
    case AGG_SUM:
    case AGG_TOTAL:
    case AGG_AVG: {
        Value n = value_to_numeric(v);
        /* SQLite: an input that is not an INTEGER after NUMERIC affinity
         * ('a', '7x', 2.0) is summed as a REAL ('3' still counts as 3). */
        bool is_int = n.type == VT_INT;
        if ((v.type == VT_TEXT || v.type == VT_BLOB) && apply_affinity(ctx->arena, v, AFF_NUMERIC).type != VT_INT) {
            is_int = false;
        }
        sum_step(st, is_int, n);
        break;
    }
    case AGG_MIN:
    case AGG_MAX: {
        int c = st->count == 1 ? 0 : value_compare_coll(v, st->best, st->coll);
        if (st->count == 1 || (kind == AGG_MIN ? c < 0 : c > 0)) {
            st->best = v;
            st->hit = true;
        }
        break;
    }
    case AGG_GROUP_CONCAT: {
        Value t = value_to_text(ctx->arena, v);
        struct AggMore *mo = more_of(st, ctx);
        size_t need = mo->len + (st->count > 1 ? sep.n : 0) + t.n + 1;
        if (need > (size_t)MAX_TEXT_BYTES + 1) return text_too_big(ctx, 0);
        if (need > mo->cap) {
            size_t nc = mo->cap ? mo->cap * 2 : 64;
            while (nc < need) nc *= 2;
            mo->buf = arena_realloc(ctx->arena, mo->buf, mo->len, nc);
            mo->cap = nc;
        }
        if (st->count > 1 && sep.n) {
            memcpy(mo->buf + mo->len, sep.u.s, sep.n);
            mo->len += sep.n;
        }
        if (t.n) memcpy(mo->buf + mo->len, t.u.s, t.n);
        mo->len += t.n;
        break;
    }
    case AGG_JSON_ARRAY:
    case AGG_JSON_OBJECT: {
        if (kind == AGG_JSON_OBJECT && v.type == VT_NULL) { /* (a NULL label adds nothing) */
            st->count--;
            break;
        }
        StrBuf *sb = json_scratch();
        struct AggMore *mo = more_of(st, ctx);
        bool ok = json_agg_append(ctx, call, sb, kind == AGG_JSON_OBJECT, v, sep, st->count);
        size_t need = mo->len + sb->len + 1;
        if (ok && need > (size_t)MAX_TEXT_BYTES + 1) ok = text_too_big(ctx, 0);
        if (ok && need > mo->cap) {
            size_t nc = mo->cap ? mo->cap * 2 : 64;
            while (nc < need) nc *= 2;
            mo->buf = arena_realloc(ctx->arena, mo->buf, mo->len, nc);
            mo->cap = nc;
        }
        if (ok && sb->len) {
            memcpy(mo->buf + mo->len, sb->buf, sb->len);
            mo->len += sb->len;
        }
        if (!ok) return false;
        break;
    }
    default: break;
    }
    return true;
}

bool agg_unsteps(AggKind kind, const Expr *call) {
    return !call->distinct && !call->nagg_order &&
           (kind == AGG_COUNT || kind == AGG_COUNT_STAR || kind == AGG_SUM || kind == AGG_TOTAL || kind == AGG_AVG);
}

bool agg_unstep(AggState *st, AggKind kind, const Expr *call, EvalCtx *ctx) {
    if (kind == AGG_COUNT_STAR) {
        st->count--;
        return true;
    }
    Value v;
    if (!eval_expr(ctx, call->args[0], &v)) return false;
    if (v.type == VT_NULL) return true;
    st->count--;
    if (kind == AGG_COUNT) return true;
    const Value n = value_to_numeric(v);
    if (!st->approx) { /* (all were integers) */
        if (!__builtin_sub_overflow(st->isum, n.u.i, &st->isum)) return true;
        st->isum = (int64_t)((uint64_t)st->isum + (uint64_t)n.u.i);
        kbn_init(st, st->isum);
        st->approx = st->overflow = true;
    }
    if (n.type == VT_REAL) {
        agg_kbn_step(st, -n.u.r);
    } else if (n.u.i != INT64_MIN) {
        kbn_step_int(st, -n.u.i);
    } else {
        kbn_step_int(st, INT64_MAX);
        kbn_step_int(st, 1);
    }
    return true;
}

bool agg_final(AggState *st, AggKind kind, const Expr *call, EvalCtx *ctx, Value *out) {
    struct AggMore *mo = st->more;
    if (mo && mo->nord) {
        size_t w = 2 + (size_t)call->nagg_order, n = mo->nord;
        SortRow *rows = arena_alloc(ctx->arena, n * sizeof *rows);
        for (size_t i = 0; i < n; i++) {
            rows[i].vals = mo->ord + i * w;
            rows[i].keys = rows[i].vals + 2;
        }
        sort_rows(rows, n, call->agg_order, call->nagg_order);
        mo->nord = 0; /* fed once, even if agg_final runs again */
        for (size_t i = 0; i < n; i++) {
            if (!agg_add(st, kind, call, rows[i].vals[0], rows[i].vals[1], ctx)) return false;
        }
    }
    switch (kind) {
    case AGG_COUNT:
    case AGG_COUNT_STAR: *out = v_int(st->count); return true;
    case AGG_SUM:
        if (!st->count) *out = v_null();
        else if (st->approx && st->overflow && !call->of_total) return db_error(ctx->err, "internal_error", ERR_AT_STATEMENT, "integer overflow");
        else if (st->approx) *out = v_result(sum_value(st));
        else *out = v_int(st->isum);
        return true;
    case AGG_TOTAL: *out = v_result(sum_value(st)); return true;
    case AGG_AVG:
        *out = st->count ? v_result(sum_value(st) / (double)st->count) : v_null();
        return true;
    case AGG_MIN:
    case AGG_MAX: *out = st->count ? st->best : v_null(); return true;
    case AGG_GROUP_CONCAT:
        *out = !st->count ? v_null() : mo && mo->buf ? v_text(mo->buf, (uint32_t)mo->len) : v_text("", 0);
        return true;
    case AGG_JSON_ARRAY:
    case AGG_JSON_OBJECT: *out = json_agg_result(ctx, call, mo && mo->buf ? mo->buf : "", mo ? mo->len : 0, kind == AGG_JSON_OBJECT); return true;
    case AGG_PERCENTILE: *out = percentile_value(mo, call); return true;
    default: break;
    }
    *out = v_null();
    return true;
}

void agg_free(AggState *st) {
    struct AggMore *mo = st->more;
    if (!mo) return;
    mo->few = NULL;
    mo->many = false;
    if (mo->iseen) {
        intset_free(mo->iseen);
        free(mo->iseen);
        mo->iseen = NULL;
    }
    if (mo->tseen) {
        bytesset_free(mo->tseen);
        free(mo->tseen);
        mo->tseen = NULL;
    }
    if (mo->seen) {
        hm_free(mo->seen);
        free(mo->seen);
        mo->seen = NULL;
    }
}
