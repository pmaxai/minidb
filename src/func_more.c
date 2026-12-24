/* More scalar functions (func_more.h), as SQLite computes them. */
#include "func_more.h"

#include "catalog.h"
#include "strbuf.h"
#include "unicode.h"
#include "util.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define UNUSED_ARGS (void)ctx, (void)call, (void)argc

/* sqlite3_value_numeric_type: text that is a whole number becomes it;
 * anything else that is not a number gives VT_NULL here (the functions
 * then answer NULL). */
static Value numeric_arg(EvalCtx *ctx, Value v) {
    if (v.type == VT_INT || v.type == VT_REAL) return v;
    if (v.type != VT_TEXT) return v_null();
    Value n = apply_affinity(ctx->arena, v, AFF_NUMERIC);
    return n.type == VT_INT || n.type == VT_REAL ? n : v_null();
}

/* sqlite3_result_double: NaN is NULL. */
static Value real_result(double r) {
    return isnan(r) ? v_null() : v_real(r);
}

typedef double (*Math1)(double);

static bool math1(EvalCtx *ctx, Value a, Value *out, Math1 f) {
    Value v = numeric_arg(ctx, a);
    *out = v.type == VT_NULL ? v_null() : real_result(f(v.type == VT_INT ? (double)v.u.i : v.u.r));
    return true;
}

#define MATH1(name, expr)                                                                   \
    static double m_##name(double x) { return expr; }                                     \
    static bool fn_##name(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) { \
        UNUSED_ARGS;                                                                        \
        return math1(ctx, argv[0], out, m_##name);                                          \
    }

MATH1(sqrt, sqrt(x))
MATH1(exp, exp(x))
MATH1(sin, sin(x))
MATH1(cos, cos(x))
MATH1(tan, tan(x))
MATH1(asin, asin(x))
MATH1(acos, acos(x))
MATH1(atan, atan(x))
MATH1(sinh, sinh(x))
MATH1(cosh, cosh(x))
MATH1(tanh, tanh(x))
MATH1(asinh, asinh(x))
MATH1(acosh, acosh(x))
MATH1(atanh, atanh(x))
MATH1(degrees, x * (180.0 / M_PI))
MATH1(radians, x * (M_PI / 180.0))

typedef double (*Math2)(double, double);

static bool math2(EvalCtx *ctx, Value a, Value b, Value *out, Math2 f) {
    Value x = numeric_arg(ctx, a), y = numeric_arg(ctx, b);
    if (x.type == VT_NULL || y.type == VT_NULL) {
        *out = v_null();
        return true;
    }
    *out = real_result(f(x.type == VT_INT ? (double)x.u.i : x.u.r, y.type == VT_INT ? (double)y.u.i : y.u.r));
    return true;
}

static bool fn_pow(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    UNUSED_ARGS;
    return math2(ctx, argv[0], argv[1], out, pow);
}

static bool fn_atan2(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    UNUSED_ARGS;
    return math2(ctx, argv[0], argv[1], out, atan2);
}

static bool fn_mod(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    UNUSED_ARGS;
    return math2(ctx, argv[0], argv[1], out, fmod);
}

static bool fn_pi(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    UNUSED_ARGS;
    (void)argv;
    *out = v_real(M_PI);
    return true;
}

/* ceil, floor, trunc: integers stay integers. */
static bool round_fn(EvalCtx *ctx, Value a, Value *out, Math1 f) {
    Value v = numeric_arg(ctx, a);
    if (v.type == VT_INT) *out = v;
    else if (v.type == VT_REAL) *out = real_result(f(v.u.r));
    else *out = v_null();
    return true;
}

static bool fn_ceil(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    UNUSED_ARGS;
    return round_fn(ctx, argv[0], out, ceil);
}

static bool fn_floor(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    UNUSED_ARGS;
    return round_fn(ctx, argv[0], out, floor);
}

static bool fn_trunc(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    UNUSED_ARGS;
    return round_fn(ctx, argv[0], out, trunc);
}

/* log(x) = log10, log(b, x) = ln x / ln b; ln, log10, log2. x ≤ 0 (or a
 * base whose ln is ≤ 0) gives NULL, as SQLite's logFunc. */
static bool log_fn(EvalCtx *ctx, int argc, Value *argv, Value *out, int kind) {
    *out = v_null();
    Value v = numeric_arg(ctx, argv[0]);
    if (v.type == VT_NULL) return true;
    double x = v.type == VT_INT ? (double)v.u.i : v.u.r;
    if (!(x > 0.0)) return true;
    double ans;
    if (argc == 2) {
        double b = log(x);
        if (!(b > 0.0)) return true;
        x = value_as_real(argv[1]); /* (SQLite type-checks argv[0] twice) */
        if (!(x > 0.0)) return true;
        ans = log(x) / b;
    } else {
        ans = kind == 10 ? log10(x) : kind == 2 ? log2(x) : log(x);
    }
    *out = real_result(ans);
    return true;
}

static bool fn_log(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    (void)call;
    return log_fn(ctx, argc, argv, out, 10);
}

static bool fn_ln(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    (void)call;
    return log_fn(ctx, argc, argv, out, 0);
}

static bool fn_log2(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    (void)call;
    return log_fn(ctx, argc, argv, out, 2);
}

/* char(c, …): code points to UTF-8 (out of range → U+FFFD). */
static bool fn_char(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    (void)call;
    char *z = arena_alloc_raw(ctx->arena, (size_t)argc * 4 + 1), *o = z;
    for (int i = 0; i < argc; i++) {
        int64_t x = value_as_int_arg(argv[i]);
        if (x < 0 || x > 0x10ffff) x = 0xfffd;
        unsigned c = (unsigned)x;
        if (c < 0x80) {
            *o++ = (char)c;
        } else if (c < 0x800) {
            *o++ = (char)(0xC0 | (c >> 6));
            *o++ = (char)(0x80 | (c & 0x3F));
        } else if (c < 0x10000) {
            *o++ = (char)(0xE0 | (c >> 12));
            *o++ = (char)(0x80 | ((c >> 6) & 0x3F));
            *o++ = (char)(0x80 | (c & 0x3F));
        } else {
            *o++ = (char)(0xF0 | (c >> 18));
            *o++ = (char)(0x80 | ((c >> 12) & 0x3F));
            *o++ = (char)(0x80 | ((c >> 6) & 0x3F));
            *o++ = (char)(0x80 | (c & 0x3F));
        }
    }
    *out = v_text(z, (uint32_t)(o - z));
    return true;
}

/* sqlite3Utf8Read: one character (overlong / surrogate forms → U+FFFD). */
static uint32_t utf8_read(const unsigned char **zp, const unsigned char *end) {
    const unsigned char *z = *zp;
    uint32_t c = *z++;
    if (c >= 0xc0) {
        static const unsigned char trans[] = {
            0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f,
            0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x1f,
            0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f,
            0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x00, 0x01, 0x02, 0x03, 0x00, 0x01, 0x00, 0x00,
        };
        c = trans[c - 0xc0];
        while (z < end && (*z & 0xc0) == 0x80) c = (c << 6) + (0x3f & *z++);
        if (c < 0x80 || (c & 0xFFFFF800) == 0xD800 || (c & 0xFFFFFFFE) == 0xFFFE) c = 0xFFFD;
    }
    *zp = z;
    return c;
}

static bool fn_unicode(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    UNUSED_ARGS;
    Value t = value_to_text(ctx->arena, argv[0]);
    if (t.type == VT_NULL || t.n == 0 || t.u.s[0] == 0) {
        *out = v_null();
        return true;
    }
    const unsigned char *z = (const unsigned char *)t.u.s;
    *out = v_int(utf8_read(&z, z + t.n));
    return true;
}

static bool too_big_text(EvalCtx *ctx, const Expr *call, size_t n) {
    if (n <= MAX_TEXT_BYTES) return false;
    db_error(ctx->err, "too_complex", call->off, "string or blob too big");
    db_error_hint(ctx->err, "a text value holds at most %u bytes", MAX_TEXT_BYTES);
    return true;
}

/* concat(x, …) / concat_ws(sep, x, …): NULLs are skipped. */
static bool concat_fn(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out, const Value *sep) {
    size_t total = 0;
    int nonnull = 0;
    for (int i = 0; i < argc; i++) {
        if (argv[i].type == VT_NULL) continue;
        argv[i] = value_to_text(ctx->arena, argv[i]);
        total += argv[i].n;
        nonnull++;
    }
    if (sep && nonnull > 1) total += (size_t)(nonnull - 1) * sep->n;
    if (too_big_text(ctx, call, total)) return false;
    char *z = arena_alloc_raw(ctx->arena, total + 1), *o = z;
    int k = 0;
    for (int i = 0; i < argc; i++) {
        if (argv[i].type == VT_NULL) continue;
        if (sep && k++) {
            memcpy(o, sep->u.s, sep->n);
            o += sep->n;
        }
        memcpy(o, argv[i].u.s, argv[i].n);
        o += argv[i].n;
    }
    *out = v_text(z, (uint32_t)(o - z));
    return true;
}

static bool fn_concat(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    return concat_fn(ctx, call, argc, argv, out, NULL);
}

static bool fn_concat_ws(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    if (argv[0].type == VT_NULL) {
        *out = v_null();
        return true;
    }
    Value sep = value_to_text(ctx->arena, argv[0]);
    return concat_fn(ctx, call, argc - 1, argv + 1, out, &sep);
}

/* sign(x): -1, 0, +1 for numbers (and numeric text), else NULL. */
static bool fn_sign(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    UNUSED_ARGS;
    Value v = numeric_arg(ctx, argv[0]);
    if (v.type == VT_INT) *out = v_int(v.u.i > 0 ? 1 : v.u.i < 0 ? -1 : 0);
    else if (v.type == VT_REAL) *out = v_int(v.u.r > 0 ? 1 : v.u.r < 0 ? -1 : 0);
    else *out = v_null();
    return true;
}

static bool fn_octet_length(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    UNUSED_ARGS;
    Value v = argv[0];
    if (v.type == VT_NULL) *out = v_null();
    else if (v.type == VT_BLOB || v.type == VT_TEXT) *out = v_int(v.n);
    else *out = v_int(value_to_text(ctx->arena, v).n);
    return true;
}

static int hexval(unsigned char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* unhex(x [, ignore]): hex digit pairs to a blob; characters of `ignore`
 * may stand between pairs; anything else gives NULL. */
static bool fn_unhex(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    UNUSED_ARGS;
    *out = v_null();
    if (argv[0].type == VT_NULL || (argc > 1 && argv[1].type == VT_NULL)) return true;
    Value h = value_to_text(ctx->arena, argv[0]);
    Value ign = argc > 1 ? value_to_text(ctx->arena, argv[1]) : v_text("", 0);
    char *b = arena_alloc_raw(ctx->arena, h.n / 2 + 1);
    size_t nb = 0;
    const unsigned char *z = (const unsigned char *)h.u.s, *end = z + h.n;
    while (z < end) {
        int hi = hexval(*z);
        if (hi < 0) {
            const unsigned char *c0 = z;
            uint32_t ch = utf8_read(&z, end);
            bool skip = false;
            const unsigned char *g = (const unsigned char *)ign.u.s, *gend = g + ign.n;
            while (g < gend && !skip) skip = utf8_read(&g, gend) == ch;
            if (!skip) return true;
            (void)c0;
            continue;
        }
        if (z + 1 >= end) return true;
        int lo = hexval(z[1]);
        if (lo < 0) return true;
        b[nb++] = (char)(hi << 4 | lo);
        z += 2;
    }
    *out = v_blob(b, (uint32_t)nb);
    return true;
}

static bool fn_zeroblob(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    UNUSED_ARGS;
    int64_t n = value_as_int_arg(argv[0]);
    if (n < 0) n = 0;
    if (too_big_text(ctx, call, (size_t)n)) return false;
    char *b = arena_alloc(ctx->arena, (size_t)n + 1);
    *out = v_blob(b, (uint32_t)n);
    return true;
}

/* A 64-bit pseudo-random generator per thread (xorshift*, seeded from
 * the clock and address space layout). */
static uint64_t rng_next(void) {
    static _Thread_local uint64_t s;
    if (!s) {
        s = (uint64_t)time(NULL) ^ (uint64_t)(uintptr_t)&s ^ 0x9E3779B97F4A7C15ull;
        if (!s) s = 1;
    }
    s ^= s >> 12;
    s ^= s << 25;
    s ^= s >> 27;
    return s * 0x2545F4914F6CDD1Dull;
}

static bool fn_random(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    UNUSED_ARGS;
    (void)argv;
    *out = v_int((int64_t)rng_next());
    return true;
}

static bool fn_randomblob(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    UNUSED_ARGS;
    int64_t n = value_as_int_arg(argv[0]);
    if (n < 1) n = 1;
    if (too_big_text(ctx, call, (size_t)n)) return false;
    char *b = arena_alloc_raw(ctx->arena, (size_t)n + 1);
    for (int64_t i = 0; i < n; i += 8) {
        uint64_t r = rng_next();
        for (int k = 0; k < 8 && i + k < n; k++) b[i + k] = (char)(r >> (8 * k));
    }
    *out = v_blob(b, (uint32_t)n);
    return true;
}

static bool fn_likely(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    UNUSED_ARGS;
    *out = argv[0];
    return true;
}

static bool fn_likelihood(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    UNUSED_ARGS;
    Value p = argv[1];
    double x = p.type == VT_REAL ? p.u.r : p.type == VT_INT ? (double)p.u.i : -1;
    if (!(x >= 0.0 && x <= 1.0)) {
        db_error(ctx->err, "syntax_error", call->off, "second argument to likelihood() must be a constant between 0.0 and 1.0");
        db_error_hint(ctx->err, "expected a probability such as 0.9");
        return false;
    }
    *out = argv[0];
    return true;
}

static int hex_digit(char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; }

/* unistr('caf\\00e9'): \\XXXX, \\uXXXX, \\+XXXXXX and \\UXXXXXXXX are code points, \\\\ a backslash. */
static bool fn_unistr(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    (void)argc;
    if (argv[0].type == VT_NULL) {
        *out = v_null();
        return true;
    }
    const Value t = value_to_text(ctx->arena, argv[0]);
    char *o = arena_alloc_raw(ctx->arena, (size_t)t.n + 1); /* (an escape is longer than what it stands for) */
    uint32_t n = 0;
    for (uint32_t i = 0; i < t.n;) {
        if (t.u.s[i] != '\\') {
            o[n++] = t.u.s[i++];
            continue;
        }
        const char c = i + 1 < t.n ? t.u.s[i + 1] : 0;
        if (c == '\\') {
            o[n++] = c;
            i += 2;
            continue;
        }
        const uint32_t from = i + (hex_digit(c) >= 0 ? 1 : 2), len = c == '+' ? 6 : c == 'U' ? 8 : c == 'u' || hex_digit(c) >= 0 ? 4 : 0;
        uint32_t cp = 0, k = 0;
        for (; k < len && from + k < t.n && hex_digit(t.u.s[from + k]) >= 0; k++) cp = cp << 4 | (uint32_t)hex_digit(t.u.s[from + k]);
        if (!len || k < len) {
            db_error(ctx->err, "syntax_error", call->off, "invalid Unicode escape");
            db_error_hint(ctx->err, "expected \\XXXX, \\uXXXX, \\+XXXXXX or \\UXXXXXXXX (hexadecimal digits), or \\\\ for a backslash");
            return false;
        }
        n += (uint32_t)utf8_put(o + n, cp > 0x10FFFF || (cp >= 0xD800 && cp < 0xE000) ? 0xFFFD : cp);
        i = from + len;
    }
    *out = v_text(o, n);
    return true;
}

/* quote(x), but a text with control characters as unistr('…'). */
static bool fn_unistr_quote(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    const Value x = argv[0];
    bool control = false;
    for (uint32_t i = 0; x.type == VT_TEXT && i < x.n && x.u.s[i]; i++) control |= (unsigned char)x.u.s[i] < 32;
    if (!control) return find_function("quote")->fn(ctx, call, argc, argv, out);
    if ((size_t)x.n * 6 > MAX_TEXT_BYTES) return text_too_big(ctx, call->off);
    StrBuf sb = {0};
    sb_puts(&sb, "unistr('");
    for (uint32_t i = 0; i < x.n && x.u.s[i]; i++) {
        const unsigned char c = (unsigned char)x.u.s[i];
        if (c < 32) {
            sb_printf(&sb, "\\u%04x", c);
            continue;
        }
        if (c == '\'' || c == '\\') sb_putc(&sb, (char)c);
        sb_putc(&sb, (char)c);
    }
    sb_puts(&sb, "')");
    *out = v_text(arena_strndup(ctx->arena, sb.buf, sb.len), (uint32_t)sb.len);
    sb_free(&sb);
    return true;
}

const FuncDef more_functions[] = {
    {"printf", 0, -1, fn_printf, false},     {"format", 0, -1, fn_printf, false},     {"sqrt", 1, 1, fn_sqrt, false},
    {"exp", 1, 1, fn_exp, false},            {"ln", 1, 1, fn_ln, false},              {"log", 1, 2, fn_log, false},
    {"log10", 1, 1, fn_log, false},          {"log2", 1, 1, fn_log2, false},          {"pow", 2, 2, fn_pow, false},
    {"power", 2, 2, fn_pow, false},          {"floor", 1, 1, fn_floor, false},        {"ceil", 1, 1, fn_ceil, false},
    {"ceiling", 1, 1, fn_ceil, false},       {"trunc", 1, 1, fn_trunc, false},        {"mod", 2, 2, fn_mod, false},
    {"pi", 0, 0, fn_pi, false},              {"sin", 1, 1, fn_sin, false},            {"cos", 1, 1, fn_cos, false},
    {"tan", 1, 1, fn_tan, false},            {"asin", 1, 1, fn_asin, false},          {"acos", 1, 1, fn_acos, false},
    {"atan", 1, 1, fn_atan, false},          {"atan2", 2, 2, fn_atan2, false},        {"sinh", 1, 1, fn_sinh, false},
    {"cosh", 1, 1, fn_cosh, false},          {"tanh", 1, 1, fn_tanh, false},          {"asinh", 1, 1, fn_asinh, false},
    {"acosh", 1, 1, fn_acosh, false},        {"atanh", 1, 1, fn_atanh, false},        {"degrees", 1, 1, fn_degrees, false},
    {"radians", 1, 1, fn_radians, false},    {"char", 0, -1, fn_char, false},         {"unicode", 1, 1, fn_unicode, false},
    {"concat", 1, -1, fn_concat, false},     {"concat_ws", 2, -1, fn_concat_ws, false}, {"sign", 1, 1, fn_sign, false},
    {"octet_length", 1, 1, fn_octet_length, false}, {"unhex", 1, 2, fn_unhex, false}, {"zeroblob", 1, 1, fn_zeroblob, false},
    {"random", 0, 0, fn_random, true}, {"randomblob", 1, 1, fn_randomblob, true}, {"likely", 1, 1, fn_likely, false},
    {"unlikely", 1, 1, fn_likely, false},    {"likelihood", 2, 2, fn_likelihood, false},
    {"unistr", 1, 1, fn_unistr, false},      {"unistr_quote", 1, 1, fn_unistr_quote, false},
};
const size_t n_more_functions = sizeof more_functions / sizeof more_functions[0];
