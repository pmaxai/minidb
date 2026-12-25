#include "functions.h"
#include "func_more.h"
#include "func_json.h"
#include "func_conn.h"
#include "distance.h"
#include "embed.h"
#include "aggregate.h"
#include "textutil.h"
#include "vector.h"
#include "util.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#include <string.h>

static bool fn_typeof(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    (void)ctx;
    (void)call;
    (void)argc;
    const char *t = value_type_name(argv[0].type);
    *out = v_text(t, (uint32_t)strlen(t));
    return true;
}

#define UNUSED_ARGS (void)ctx, (void)call, (void)argc

static bool any_null(int argc, const Value *argv) {
    for (int i = 0; i < argc; i++) {
        if (argv[i].type == VT_NULL) return true;
    }
    return false;
}

static bool fn_abs(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    UNUSED_ARGS;
    Value v = argv[0];
    if (v.type == VT_NULL) {
        *out = v;
        return true;
    }
    bool textual = v.type == VT_TEXT || v.type == VT_BLOB; /* SQLite: abs('12') = 12.0 */
    v = value_to_numeric(v);
    if (textual) {
        *out = v_real(fabs(v.type == VT_INT ? (double)v.u.i : v.u.r));
    } else if (v.type == VT_INT) {
        if (v.u.i == INT64_MIN) return db_error(ctx->err, "internal_error", ERR_AT_STATEMENT, "integer overflow");
        *out = v_int(v.u.i < 0 ? -v.u.i : v.u.i);
    } else {
        *out = v_real(fabs(v.u.r));
    }
    return true;
}

static bool fn_coalesce(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    UNUSED_ARGS;
    *out = v_null();
    for (int i = 0; i < argc; i++) {
        if (argv[i].type != VT_NULL) {
            *out = argv[i];
            break;
        }
    }
    return true;
}

/* The collation that min, max and nullif compare with: the first argument's
 * that has one. */
static int args_collation(const Expr *call) {
    for (int i = 0; i < call->nargs; i++) {
        const int c = expr_own_collation(call->args[i]);
        if (c >= 0) return c;
    }
    return COLL_BINARY;
}

static bool fn_nullif(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    UNUSED_ARGS;
    bool eq = argv[0].type != VT_NULL && argv[1].type != VT_NULL && value_compare_coll(argv[0], argv[1], args_collation(call)) == 0;
    *out = eq ? v_null() : argv[0];
    return true;
}

/* iif(c1, v1, c2, v2, …, otherwise) */
static bool fn_iif(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    UNUSED_ARGS;
    int i = 0;
    while (i + 1 < argc && value_truth(argv[i]) != 1) i += 2;
    *out = i + 1 < argc ? argv[i + 1] : i < argc ? argv[i] : v_null();
    return true;
}

/* coalesce, ifnull, iif: arguments behind the one that is the result are
 * not computed (they may fail, or take long). */
static bool call_lazily(EvalCtx *ctx, const Expr *e, bool cases, Value *out) {
    int i = 0;
    for (; i + 1 < e->nargs; i += 1 + cases) {
        if (!eval_expr(ctx, e->args[i], out)) return false;
        if (cases ? value_truth(*out) == 1 : out->type != VT_NULL) return !cases || eval_expr(ctx, e->args[i + 1], out);
    }
    *out = v_null();
    return i >= e->nargs || eval_expr(ctx, e->args[i], out);
}

/* like(p, x [, e]): x LIKE p [ESCAPE e]; glob(p, x): x GLOB p. */
static bool fn_like(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    return like_values(ctx, argv[1], argv[0], argc > 2 ? &argv[2] : NULL, false, call->off, out);
}

static bool fn_glob(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    (void)argc;
    return like_values(ctx, argv[1], argv[0], NULL, true, call->off, out);
}

static bool fn_length(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    UNUSED_ARGS;
    Value v = argv[0];
    switch (v.type) {
    case VT_NULL: *out = v; break;
    case VT_BLOB: *out = v_int(v.n); break;
    case VT_VECTOR: *out = v_int(v.n); break;
    case VT_TEXT: /* characters before the first NUL, as SQLite */
        v = value_to_nul(v);
        *out = v_int((int64_t)utf8_length(v.u.s, v.n));
        break;
    default: {
        Value t = value_to_text(ctx->arena, v);
        *out = v_int(t.n);
    }
    }
    return true;
}

static bool change_case(EvalCtx *ctx, Value *argv, Value *out, bool upper) {
    if (argv[0].type == VT_NULL) {
        *out = argv[0];
        return true;
    }
    Value t = value_to_text(ctx->arena, argv[0]);
    char *s = arena_strndup(ctx->arena, t.u.s, t.n);
    for (uint32_t i = 0; i < t.n; i++) {
        char c = s[i];
        if (upper && c >= 'a' && c <= 'z') s[i] = (char)(c - 32);
        if (!upper && c >= 'A' && c <= 'Z') s[i] = (char)(c + 32);
    }
    *out = v_text(s, t.n);
    return true;
}

static bool fn_lower(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    UNUSED_ARGS;
    return change_case(ctx, argv, out, false);
}

static bool fn_upper(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    UNUSED_ARGS;
    return change_case(ctx, argv, out, true);
}

static int64_t wrap_add(int64_t a, int64_t b) { return (int64_t)((uint64_t)a + (uint64_t)b); }
static int64_t wrap_sub(int64_t a, int64_t b) { return (int64_t)((uint64_t)a - (uint64_t)b); }

static bool fn_substr(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    UNUSED_ARGS;
    if (any_null(argc, argv)) {
        *out = v_null();
        return true;
    }
    Value x = argv[0];
    bool blob = x.type == VT_BLOB;
    if (blob && x.n == 0) { /* SQLite: an empty blob has no data -> NULL */
        *out = v_null();
        return true;
    }
    if (!blob) x = value_to_nul(value_to_text(ctx->arena, x));
    int64_t len = blob ? (int64_t)x.n : (int64_t)utf8_length(x.u.s, x.n);
    int64_t p1 = value_as_int_arg(argv[1]);
    /* without a length: SQLite's length limit (1e9), not "infinite", so a
     * hugely negative start still gives '' */
    int64_t p2 = argc == 3 ? value_as_int_arg(argv[2]) : 1000000000;
    /* SQLite's steps in 64 bits that wrap around (substr(x, -2^63, 1e20)
     * gives all but the last character there) */
    bool neg2 = false;
    if (p2 < 0) {
        neg2 = true;
        p2 = wrap_sub(0, p2);
    }
    if (p1 < 0) {
        p1 = wrap_add(p1, len);
        if (p1 < 0) {
            p2 = wrap_add(p2, p1);
            if (p2 < 0) p2 = 0;
            p1 = 0;
        }
    } else if (p1 > 0) {
        p1--;
    } else if (p2 > 0) {
        p2--;
    }
    if (neg2) {
        p1 = wrap_sub(p1, p2);
        if (p1 < 0) {
            p2 = wrap_add(p2, p1);
            p1 = 0;
        }
    }
    /* (its loops skip p1 characters and take p2 while there are any: a
     * negative count runs to the end) */
    if (p1 < 0 || p1 > len) p1 = len;
    if (p2 < 0 || p2 > len - p1) p2 = len - p1;
    size_t b0, b1;
    if (blob || (size_t)len == x.n) { /* (as many characters as bytes: ASCII) */
        b0 = (size_t)p1;
        b1 = (size_t)(p1 + p2);
    } else {
        b0 = utf8_offset(x.u.s, x.n, (size_t)p1);
        b1 = b0 + utf8_offset(x.u.s + b0, x.n - b0, (size_t)p2);
    }
    *out = blob ? v_blob(x.u.s + b0, (uint32_t)(b1 - b0)) : json_plain(ctx->arena, v_text(x.u.s + b0, (uint32_t)(b1 - b0)));
    return true;
}

/* mode: 1 = left, 2 = right, 3 = both */
static bool do_trim(EvalCtx *ctx, int argc, Value *argv, Value *out, int mode) {
    if (any_null(argc, argv)) {
        *out = v_null();
        return true;
    }
    Value x = value_to_text(ctx->arena, argv[0]);
    const Value set = argc > 1 ? value_to_nul(value_to_text(ctx->arena, argv[1])) : v_text(" ", 1);
    size_t start = 0, end = x.n;
    for (;;) {
        if (!(mode & 1) || start >= end) break;
        size_t j = start;
        uint32_t c = utf8_next(x.u.s, end, &j);
        bool in = false;
        for (size_t k = 0; k < set.n && !in;) in = utf8_next(set.u.s, set.n, &k) == c;
        if (!in) break;
        start = j;
    }
    while ((mode & 2) && end > start) {
        size_t cs = end - 1;
        while (cs > start && ((unsigned char)x.u.s[cs] & 0xC0) == 0x80) cs--;
        size_t j = cs;
        uint32_t c = utf8_next(x.u.s, end, &j);
        bool in = false;
        for (size_t k = 0; k < set.n && !in;) in = utf8_next(set.u.s, set.n, &k) == c;
        if (!in) break;
        end = cs;
    }
    *out = json_plain(ctx->arena, v_text(x.u.s + start, (uint32_t)(end - start)));
    return true;
}

static bool fn_trim(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    (void)call;
    return do_trim(ctx, argc, argv, out, 3);
}

static bool fn_ltrim(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    (void)call;
    return do_trim(ctx, argc, argv, out, 1);
}

static bool fn_rtrim(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    (void)call;
    return do_trim(ctx, argc, argv, out, 2);
}

/* The first n-byte needle in [p, end), or NULL. (Under the address
 * sanitizer memmem checks the whole rest at every call, which makes many
 * matches quadratic: there it is memchr for the first byte, linear unless
 * that byte is frequent.) */
static const char *find_bytes(const char *p, const char *end, const char *needle, size_t n) {
#ifdef __SANITIZE_ADDRESS__
    while ((size_t)(end - p) >= n && (p = memchr(p, needle[0], (size_t)(end - p) - n + 1)) != NULL) {
        if (memcmp(p + 1, needle + 1, n - 1) == 0) return p;
        p++;
    }
    return NULL;
#else
    return memmem(p, (size_t)(end - p), needle, n);
#endif
}

static bool fn_replace(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    UNUSED_ARGS;
    /* SQLite's order: NULL X or Y gives NULL; an empty Y returns X (as text),
     * even when Z is NULL. */
    if (argv[0].type == VT_NULL || argv[1].type == VT_NULL) {
        *out = v_null();
        return true;
    }
    Value y = value_to_text(ctx->arena, argv[1]);
    if (y.n == 0 || !y.u.s[0]) {
        *out = value_to_text(ctx->arena, argv[0]); /* as text, like SQLite */
        return true;
    }
    if (argv[2].type == VT_NULL) {
        *out = v_null();
        return true;
    }
    Value x = value_to_text(ctx->arena, argv[0]);
    Value z = value_to_text(ctx->arena, argv[2]);
    if (x.n < y.n) {
        *out = x;
        return true;
    }
    /* the matches (left to right, not overlapping) counted first: the
     * size is known (and checked) before anything is copied, and the text
     * between matches goes over in one piece */
    const char *end = x.u.s + x.n;
    size_t hits = 0;
    for (const char *p = x.u.s; (p = find_bytes(p, end, y.u.s, y.n)) != NULL; p += y.n) hits++;
    const uint64_t len = (uint64_t)x.n - (uint64_t)hits * y.n + (uint64_t)hits * z.n;
    if (len > MAX_TEXT_BYTES) return text_too_big(ctx, call->off);
    char *o = arena_alloc_raw(ctx->arena, (size_t)len + 1), *w = o;
    const char *p = x.u.s;
    for (const char *m; hits && (m = find_bytes(p, end, y.u.s, y.n)) != NULL; p = m + y.n, hits--) {
        memcpy(w, p, (size_t)(m - p));
        w += m - p;
        if (z.n) memcpy(w, z.u.s, z.n);
        w += z.n;
    }
    memcpy(w, p, (size_t)(end - p));
    w += end - p;
    *w = 0;
    *out = v_text(o, (uint32_t)len);
    return true;
}

static bool fn_instr(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    UNUSED_ARGS;
    if (any_null(argc, argv)) {
        *out = v_null();
        return true;
    }
    bool blobs = argv[0].type == VT_BLOB && argv[1].type == VT_BLOB;
    Value x = blobs ? argv[0] : value_to_text(ctx->arena, argv[0]);
    Value y = blobs ? argv[1] : value_to_text(ctx->arena, argv[1]);
    int64_t pos = 0;
    const char *at = !y.n ? x.u.s : x.n ? memmem(x.u.s, x.n, y.u.s, y.n) : NULL;
    if (!y.n) pos = 1;
    else if (at) pos = blobs ? at - x.u.s + 1 : (int64_t)utf8_length(x.u.s, (size_t)(at - x.u.s)) + 1;
    *out = v_int(pos);
    return true;
}

/* Rounds half away from zero. */
/* round(x, n) for x >= 0 as SQLite does it: its printf("%!.*f") takes
 * 26 significant decimal digits of the exact binary value and rounds
 * them half away from zero (round(41.55, 1) = 41.5, since 41.55 is
 * 41.5499999…; round(0.125, 2) = 0.13, an exact tie). */
static double round_decimal(double x, int n) {
    char buf[64];
    snprintf(buf, sizeof buf, "%.25e", x);
    char dig[40];
    int nd = 0;
    const char *p = buf;
    for (; *p && *p != 'e'; p++) {
        if (*p >= '0' && *p <= '9' && nd < (int)sizeof dig - 2) dig[nd++] = *p;
    }
    int e10 = *p ? atoi(p + 1) : 0; /* x = d.ddd × 10^e10 */
    int keep = e10 + 1 + n;         /* digits at or above 10^-n */
    if (keep >= nd) return x;
    if (keep < 0) return 0.0;
    bool up = dig[keep] >= '5';
    int i = keep - 1;
    while (up && i >= 0) { /* add one at the last kept digit */
        if (dig[i] == '9') {
            dig[i--] = '0';
        } else {
            dig[i]++;
            up = false;
        }
    }
    char res[64];
    if (up) { /* all nines: 0.999… → 1.000… */
        snprintf(res, sizeof res, "0.1e%d", e10 + 2);
    } else if (keep == 0) {
        return 0.0;
    } else {
        snprintf(res, sizeof res, "0.%.*se%d", keep, dig, e10 + 1);
    }
    return strtod(res, NULL);
}

/* The same where the digits after it cannot be near a tie: the quotient of
 * two integers that are exact as doubles is the double nearest to it. */
static bool round_quick(double x, int n, double *out) {
    static const double ten[] = {1e0, 1e1, 1e2, 1e3, 1e4, 1e5, 1e6, 1e7, 1e8, 1e9, 1e10, 1e11, 1e12, 1e13, 1e14, 1e15};
    if (n > 15) return false;
    const double p = x * ten[n];
    if (!(p < 1e15)) return false;
    const double k = (double)(int64_t)p, rest = p - k;
    if (fabs(rest - 0.5) <= p * 1e-15 + 1e-12) return false;
    *out = (rest > 0.5 ? k + 1 : k) / ten[n];
    return true;
}

static bool fn_round(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    UNUSED_ARGS;
    if (any_null(argc, argv)) {
        *out = v_null();
        return true;
    }
    double r = value_as_real(argv[0]);
    int64_t n = argc > 1 ? value_as_int_arg(argv[1]) : 0;
    if (n < 0) n = 0;
    if (n > 30) n = 30;
    if (!(fabs(r) < 4503599627370496.0)) { /* (2^52: no digits behind the point from here on) */
        *out = v_real(r);
        return true;
    }
    if (n == 0) {
        double t = (double)(int64_t)(fabs(r) + 0.5);
        *out = v_real(r < 0 ? -t : t);
        return true;
    }
    double v;
    if (!round_quick(fabs(r), (int)n, &v)) v = round_decimal(fabs(r), (int)n);
    *out = v_real(r < 0 ? -v : v);
    return true;
}

static bool fn_hex(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    UNUSED_ARGS;
    static const char digits[] = "0123456789ABCDEF";
    Value x = argv[0];
    if (x.type == VT_NULL) {
        *out = v_text("", 0);
        return true;
    }
    if (x.type != VT_BLOB) x = value_to_text(ctx->arena, x);
    if ((size_t)x.n * 2 > MAX_TEXT_BYTES) return text_too_big(ctx, call->off);
    char *s = arena_alloc_raw(ctx->arena, (size_t)x.n * 2 + 1);
    for (uint32_t i = 0; i < x.n; i++) {
        unsigned char c = (unsigned char)x.u.s[i];
        s[2 * i] = digits[c >> 4];
        s[2 * i + 1] = digits[c & 15];
    }
    s[2 * (size_t)x.n] = 0;
    *out = v_text(s, x.n * 2);
    return true;
}

/* quote(x): x as an SQL literal ('it''s', X'0A', NULL, numbers as text). */
static bool fn_quote(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    UNUSED_ARGS;
    static const char digits[] = "0123456789ABCDEF";
    Value x = argv[0];
    if ((x.type == VT_BLOB || x.type == VT_TEXT) && (size_t)x.n * 2 + 3 > MAX_TEXT_BYTES) {
        return text_too_big(ctx, call->off);
    }
    StrBuf sb;
    sb_init(&sb);
    if (x.type == VT_NULL) {
        sb_puts(&sb, "NULL");
    } else if (x.type == VT_BLOB) {
        sb_puts(&sb, "X'");
        for (uint32_t i = 0; i < x.n; i++) {
            unsigned char c = (unsigned char)x.u.s[i];
            sb_putc(&sb, digits[c >> 4]);
            sb_putc(&sb, digits[c & 15]);
        }
        sb_putc(&sb, '\'');
    } else if (x.type == VT_REAL && isinf(x.u.r)) {
        sb_puts(&sb, x.u.r < 0 ? "-9.0e+999" : "9.0e+999");
    } else if (x.type == VT_TEXT) {
        x = value_to_nul(x);
        sb_putc(&sb, '\'');
        for (uint32_t i = 0; i < x.n; i++) {
            if (x.u.s[i] == '\'') sb_putc(&sb, '\'');
            sb_putc(&sb, x.u.s[i]);
        }
        sb_putc(&sb, '\'');
    } else {
        Value t = value_to_text(ctx->arena, x);
        sb_append(&sb, t.u.s, t.n);
    }
    char *s = arena_strndup(ctx->arena, sb.buf ? sb.buf : "", sb.len);
    *out = v_text(s, (uint32_t)sb.len);
    sb_free(&sb);
    return true;
}

static bool minmax(const Expr *call, int argc, Value *argv, Value *out, int sign) {
    if (any_null(argc, argv)) {
        *out = v_null();
        return true;
    }
    /* Ties as in SQLite's minmaxFunc: min() takes the later of equal
     * values, max() keeps the earlier (min(0.0, 0) is 0, max(0.0, 0) 0.0). */
    const int coll = args_collation(call);
    Value best = argv[0];
    for (int i = 1; i < argc; i++) {
        int c = value_compare_coll(argv[i], best, coll) * sign;
        if (c > 0 || (c == 0 && sign < 0)) best = argv[i];
    }
    *out = best;
    return true;
}

static bool fn_min(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    (void)ctx;
    return minmax(call, argc, argv, out, -1);
}

static bool fn_max(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    (void)ctx;
    return minmax(call, argc, argv, out, 1);
}

bool vector_of_text(EvalCtx *ctx, Expr *from, Value v, Value *out, DbError *err) {
    const bool kept = from->konst && from->kind != EX_FUNC;
    if (kept && from->cache_store.done) {
        *out = from->cache_store.v;
        return true;
    }
    /* (a type error found while running: the statement's start) */
    if (!vector_from_json(kept && ctx->keep ? ctx->keep : ctx->arena, v.u.s, v.n, out, err, ERR_AT_STATEMENT)) return false;
    if (kept) {
        from->cache_store.v = *out;
        from->cache_store.done = true;
    }
    return true;
}

/* Argument i as a vector: vectors as is, JSON text parsed. *out NULL if
 * the argument is NULL. */
static bool arg_vector(EvalCtx *ctx, const Expr *call, int i, Value v, Value *out) {
    if (v.type == VT_NULL || v.type == VT_VECTOR) {
        *out = v;
        return true;
    }
    if (v.type == VT_TEXT) return vector_of_text(ctx, call->args[i], v, out, ctx->err);
    db_error(ctx->err, "syntax_error", ERR_AT_STATEMENT, "%s(): argument %d is not a vector",
             call->name, i + 1);
    db_error_hint(ctx->err, "use vector('[...]') or a VECTOR column");
    return false;
}

static bool fn_vector(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    UNUSED_ARGS;
    return arg_vector(ctx, call, 0, argv[0], out);
}

static bool fn_vec_dims(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    UNUSED_ARGS;
    Value v;
    if (!arg_vector(ctx, call, 0, argv[0], &v)) return false;
    *out = v.type == VT_NULL ? v : v_int(v.n);
    return true;
}

static bool fn_vec_to_json(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    UNUSED_ARGS;
    Value v;
    if (!arg_vector(ctx, call, 0, argv[0], &v)) return false;
    if (v.type == VT_NULL) {
        *out = v;
        return true;
    }
    StrBuf sb;
    sb_init(&sb);
    vector_to_json(&sb, v.u.v, v.n);
    *out = v_text(arena_strndup(ctx->arena, sb_cstr(&sb), sb.len), (uint32_t)sb.len);
    sb_free(&sb);
    return true;
}

static bool vec_pair(EvalCtx *ctx, const Expr *call, Value *argv, Value *a, Value *b) {
    if (!arg_vector(ctx, call, 0, argv[0], a) || !arg_vector(ctx, call, 1, argv[1], b)) return false;
    if (a->type == VT_NULL || b->type == VT_NULL) return true;
    if (a->n != b->n) {
        db_error(ctx->err, "vector_dimension_mismatch", ERR_AT_STATEMENT,
                 "%s(): vectors have different dimensions (%u and %u)", call->name, a->n, b->n);
        db_error_hint(ctx->err, "expected %u dimensions, got %u", a->n, b->n);
        return false;
    }
    return true;
}

static bool fn_vec_distance_l2(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    UNUSED_ARGS;
    Value a, b;
    if (!vec_pair(ctx, call, argv, &a, &b)) return false;
    if (a.type == VT_NULL || b.type == VT_NULL) *out = v_null();
    else *out = v_real(distance_l2(a.u.v, b.u.v, a.n));
    return true;
}

static bool fn_vec_distance_cosine(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    UNUSED_ARGS;
    Value a, b;
    if (!vec_pair(ctx, call, argv, &a, &b)) return false;
    double d;
    if (a.type == VT_NULL || b.type == VT_NULL || !distance_cosine(a.u.v, b.u.v, a.n, &d)) *out = v_null();
    else *out = v_real(d);
    return true;
}

/* embed(text [, model [, purpose]]): the text's vector from a built-in
 * model (default model without one). purpose ('query', 'document', …)
 * puts the model's prompt for it before the text when its files define
 * one (embed_with_prompt); without purpose the default prompt, if any. */
static bool fn_embed(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    const char *name = NULL;
    if (argc >= 2 && argv[1].type != VT_NULL) {
        Value t = value_to_text(ctx->arena, argv[1]);
        name = arena_strndup(ctx->arena, t.u.s, t.n);
    }
    const ModelInfo *info = embed_model_info(name, ctx->err, argc >= 2 ? call->args[1]->off : call->off);
    if (!info) return false;
    if (argv[0].type == VT_NULL) {
        *out = v_null();
        return true;
    }
    LoadedModel *m = embed_load(info, ctx->err, call->off);
    if (!m) return false;
    Value t = value_to_text(ctx->arena, argv[0]);
    Value purpose = argc >= 3 ? argv[2] : v_null();
    if (purpose.type != VT_NULL) purpose = value_to_text(ctx->arena, purpose);
    size_t n;
    const char *text = embed_with_prompt(info, purpose.type == VT_NULL ? NULL : purpose.u.s,
                                         purpose.type == VT_NULL ? 0 : purpose.n, t.u.s, t.n, ctx->arena, &n);
    float *v = arena_alloc_raw(ctx->arena, sizeof(float) * (size_t)info->dims);
    if (!embed_text(m, text, n, v, ctx->err, call->off)) return false;
    Value r = {.type = VT_VECTOR, .n = (uint32_t)info->dims};
    r.u.v = v;
    *out = r;
    return true;
}

static const FuncDef functions[] = {
    {"vector", 1, 1, fn_vector, false},     {"vec_dims", 1, 1, fn_vec_dims, false},
    {"vec_to_json", 1, 1, fn_vec_to_json, false},
    {"vec_distance_l2", 2, 2, fn_vec_distance_l2, false},
    {"vec_distance_cosine", 2, 2, fn_vec_distance_cosine, false},
    {"embed", 1, 3, fn_embed, false},
    {"typeof", 1, 1, fn_typeof, false},     {"abs", 1, 1, fn_abs, false},
    {"coalesce", 2, -1, fn_coalesce, false}, {"ifnull", 2, 2, fn_coalesce, false},
    {"nullif", 2, 2, fn_nullif, false},     {"iif", 2, -1, fn_iif, false},
    {"if", 2, -1, fn_iif, false},           {"like", 2, 3, fn_like, false}, {"glob", 2, 2, fn_glob, false},
    {"length", 1, 1, fn_length, false},     {"lower", 1, 1, fn_lower, false},
    {"upper", 1, 1, fn_upper, false},       {"substr", 2, 3, fn_substr, false},
    {"substring", 2, 3, fn_substr, false},  {"trim", 1, 2, fn_trim, false},
    {"ltrim", 1, 2, fn_ltrim, false},       {"rtrim", 1, 2, fn_rtrim, false},
    {"replace", 3, 3, fn_replace, false},   {"instr", 2, 2, fn_instr, false},
    {"round", 1, 2, fn_round, false},       {"hex", 1, 1, fn_hex, false}, {"quote", 1, 1, fn_quote, false},
    {"min", 2, -1, fn_min, false},          {"max", 2, -1, fn_max, false},
};

/* Aggregates, and what only a window or a keyword search has: computed
 * elsewhere (aggregate.c, window.c, fts), here by name and arguments. */
static const FuncDef aggregates[] = {
    {"count", 0, 1, NULL, false},           {"sum", 1, 1, NULL, false},              {"total", 1, 1, NULL, false},
    {"avg", 1, 1, NULL, false},             {"min", 1, 1, NULL, false},              {"max", 1, 1, NULL, false},
    {"group_concat", 1, 2, NULL, false},    {"string_agg", 2, 2, NULL, false},       {"json_group_array", 1, 1, NULL, false},
    {"json_group_object", 2, 2, NULL, false}, {"jsonb_group_array", 1, 1, NULL, false}, {"jsonb_group_object", 2, 2, NULL, false},
    {"median", 1, 1, NULL, false},          {"percentile", 2, 2, NULL, false},       {"percentile_cont", 2, 2, NULL, false},
    {"percentile_disc", 2, 2, NULL, false}, {"bm25", 1, -1, NULL, false},            {"highlight", 4, 4, NULL, false},
    {"snippet", 6, 6, NULL, false},
};
static const FuncDef window_only[] = {
    {"row_number", 0, 0, NULL, false}, {"rank", 0, 0, NULL, false},        {"dense_rank", 0, 0, NULL, false}, {"percent_rank", 0, 0, NULL, false},
    {"cume_dist", 0, 0, NULL, false},  {"ntile", 1, 1, NULL, false},       {"lag", 1, 3, NULL, false},        {"lead", 1, 3, NULL, false},
    {"first_value", 1, 1, NULL, false}, {"last_value", 1, 1, NULL, false}, {"nth_value", 2, 2, NULL, false},
};

static const size_t n_functions = sizeof functions / sizeof *functions, n_aggregates = sizeof aggregates / sizeof *aggregates,
                    n_window_only = sizeof window_only / sizeof *window_only;
static const struct FuncSet {
    const FuncDef *f;
    const size_t *n;
    bool scalar;
} sets[] = {{functions, &n_functions, true},           {more_functions, &n_more_functions, true}, {date_functions, &n_date_functions, true},
            {conn_functions, &n_conn_functions, true}, {json_functions, &n_json_functions, true}, {aggregates, &n_aggregates, false},
            {window_only, &n_window_only, false}};

const FuncDef *function_at(size_t i, bool *scalar) {
    for (size_t k = 0; k < sizeof sets / sizeof *sets; k++) {
        *scalar = sets[k].scalar;
        if (i < *sets[k].n) return &sets[k].f[i];
        i -= *sets[k].n;
    }
    return NULL;
}

const FuncDef *find_function(const char *name) {
    const size_t n = strlen(name);
    for (const struct FuncSet *s = sets; s->scalar; s++) {
        for (size_t i = 0; i < *s->n; i++) {
            const char *f = s->f[i].name;
            if ((f[0] | 0x20) == (name[0] | 0x20) && ascii_casecmp_n(f, strlen(f), name, n) == 0) return &s->f[i];
        }
    }
    return NULL;
}

const FuncDef *check_function(const Expr *e, DbError *err) {
    const FuncDef *f = find_function(e->name);
    for (size_t i = 0; !f && i < sizeof window_only / sizeof *window_only; i++) {
        const char *w = window_only[i].name;
        if (ascii_casecmp_n(w, strlen(w), e->name, strlen(e->name)) != 0) continue;
        db_error(err, "misuse_of_aggregate", e->off, "misuse of window function %s()", w);
        db_error_hint(err, "%s() is a window function: it needs OVER, e.g. %s() OVER (ORDER BY …); window functions "
                           "are allowed in the SELECT list and ORDER BY",
                      w, w);
        return NULL;
    }
    if (!f) {
        db_error(err, "no_such_function", e->off, "no such function: %s", e->name);
        NameHint h;
        name_hint_init(&h, e->name);
        const FuncDef *g;
        bool scalar;
        for (size_t i = 0; (g = function_at(i, &scalar)); i++) name_hint_add(&h, g->name);
        char best[256];
        name_hint_best(&h, "", "()", best, sizeof best);
        if (h.nbest) db_error_hint(err, "did you mean %s?", best);
        return NULL;
    }
    if (e->nargs < f->min_args || (f->max_args >= 0 && e->nargs > f->max_args) || e->star_arg) {
        db_error(err, "wrong_argument_count", e->off, "wrong number of arguments to function %s()", e->name);
        if (f->min_args == f->max_args) {
            db_error_hint(err, "%s() takes %d argument%s", f->name, f->min_args, f->min_args == 1 ? "" : "s");
        } else if (f->max_args < 0) {
            db_error_hint(err, "%s() takes at least %d arguments", f->name, f->min_args);
        } else {
            db_error_hint(err, "%s() takes %d to %d arguments", f->name, f->min_args, f->max_args);
        }
        return NULL;
    }
    return f;
}

static bool call(EvalCtx *ctx, const FuncDef *f, const Expr *e, Value *out) {
    if (f->fn == fn_coalesce || f->fn == fn_iif) return call_lazily(ctx, e, f->fn == fn_iif, out);
    Value stackv[8];
    Value *argv = e->nargs <= 8 ? stackv : arena_alloc(ctx->arena, sizeof(Value) * (size_t)e->nargs);
    for (int i = 0; i < e->nargs; i++) {
        if (!eval_expr(ctx, e->args[i], &argv[i])) return false;
    }
    return f->fn(ctx, e, e->nargs, argv, out);
}

bool call_function(EvalCtx *ctx, const Expr *e, Value *out) {
    /* bind set fdef only for scalar calls, so the (string-comparing)
     * aggregate check runs just for unbound expressions */
    if (!e->fdef && aggregate_kind(e) != AGG_NONE) {
        db_error(ctx->err, "misuse_of_aggregate", e->off, "misuse of aggregate: %s()", e->name);
        db_error_hint(ctx->err, "aggregates are allowed in the SELECT list, HAVING and ORDER BY");
        return false;
    }
    if (e->cache && e->cache->done) {
        *out = e->cache->v;
        return true;
    }
    const FuncDef *f = e->fdef ? e->fdef : check_function(e, ctx->err);
    if (!f) return false;
    if (!e->cache) return call(ctx, f, e, out);
    Arena *was = eval_keeping(ctx);
    const bool ok = call(ctx, f, e, out);
    ctx->arena = was;
    if (ok) *e->cache = (struct ExprCache){true, *out};
    return ok;
}
