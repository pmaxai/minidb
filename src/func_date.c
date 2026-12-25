/* Date and time functions (SPEC stage 13): date, time, datetime,
 * julianday, unixepoch, strftime, timediff and CURRENT_DATE/TIME/
 * TIMESTAMP, with SQLite's time values, modifiers (datetime.h) and formats
 * (reference/sqlite-doc/lang_datefunc.html). Any error gives NULL. 'now' is
 * read once per statement.
 *
 * Ownership: results live in the statement arena. */
#include "func_more.h"

#include "datetime.h"
#include "util.h"

#include <stdio.h>
#include <string.h>

/* A value as C text (NULL for SQL NULL), cut at a NUL byte. */
static const char *arg_text(EvalCtx *ctx, Value v) {
    if (v.type == VT_NULL) return NULL;
    v = value_to_text(ctx->arena, v);
    char *z = arena_alloc_raw(ctx->arena, (size_t)v.n + 1);
    memcpy(z, v.u.s, v.n);
    z[v.n] = 0;
    return z;
}

bool clock_error(const Expr *call, DbError *err) {
    static const char *const where[] = {"", "a CHECK constraint", "a generated column", "an index"};
    db_error(err, "syntax_error", ERR_AT_STATEMENT, "non-deterministic use of %s() in %s", call->name, where[call->pure]);
    db_error_hint(err, "'now' and 'localtime' give another value every time: %s",
                  call->pure == PURE_CHECK ? "compare with the time in a BEFORE INSERT trigger, or in the statement" : "keep the time in a column of its own (DEFAULT CURRENT_TIMESTAMP), or compute with 'now' in the query");
    return false;
}

/* Did call read the clock where the answer must stay the same? (Then the
 * error is set.) */
static bool clock_refused(EvalCtx *ctx, const Expr *call) {
    return dt_clock_read && call->pure && !clock_error(call, ctx->err);
}

/* The time value and modifiers → p; false: the result is NULL (or an
 * error: undated). */
static bool read_date(EvalCtx *ctx, int argc, const Value *argv, DateTime *p) {
    memset(p, 0, sizeof *p);
    if (argc == 0) return dt_set_now(p) == 0;
    if (argv[0].type == VT_INT || argv[0].type == VT_REAL) {
        dt_set_raw_number(p, value_as_real(argv[0]));
    } else {
        const char *z = arg_text(ctx, argv[0]);
        if (!z || dt_parse_date_or_time(z, p)) return false;
    }
    for (int i = 1; i < argc; i++) {
        const char *z = arg_text(ctx, argv[i]);
        if (!z || dt_parse_modifier(z, p, i) || p->isError) return false;
    }
    dt_compute_jd(p);
    if (p->isError || !dt_valid_jd(p->iJD)) return false;
    if (argc == 1 && p->validYMD && p->D > 28) p->validYMD = false; /* 2023-02-31 → 2023-03-03 */
    return true;
}

static bool is_date(EvalCtx *ctx, const Expr *call, int argc, const Value *argv, DateTime *p) {
    dt_clock_read = false;
    return read_date(ctx, argc, argv, p) && !clock_refused(ctx, call);
}

/* What a function returns after is_date was false: NULL, or the error. */
static bool undated(EvalCtx *ctx, const Expr *call, Value *out) {
    *out = v_null();
    return !clock_refused(ctx, call);
}

static Value text_result(EvalCtx *ctx, const char *s, size_t n) {
    return v_text(arena_strndup(ctx->arena, s, n), (uint32_t)n);
}

static bool fn_julianday(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    DateTime x;
    if (!is_date(ctx, call, argc, argv, &x)) return undated(ctx, call, out);
    dt_compute_jd(&x);
    *out = v_real((double)x.iJD / 86400000.0);
    return true;
}

static bool fn_unixepoch(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    DateTime x;
    if (!is_date(ctx, call, argc, argv, &x)) return undated(ctx, call, out);
    dt_compute_jd(&x);
    if (x.useSubsec) *out = v_real((double)(x.iJD - 210866760000000LL) / 1000.0);
    else *out = v_int(x.iJD / 1000 - 210866760000LL);
    return true;
}

/* v, 0 or more, as so many digits at p; behind them. */
static char *digits(char *p, int v, int n) {
    for (int i = n; i--; v /= 10) p[i] = (char)('0' + v % 10);
    return p + n;
}

static int fmt_ymd(char *b, const DateTime *x) {
    char *p = b;
    if (x->Y < 0) *p++ = '-';
    p = digits(p, (x->Y < 0 ? -x->Y : x->Y) % 10000, 4);
    *p++ = '-';
    p = digits(p, x->M % 100, 2);
    *p++ = '-';
    return (int)(digits(p, x->D % 100, 2) - b);
}

static int fmt_hms(char *b, const DateTime *x) {
    const int ms = x->useSubsec ? (int)(1000.0 * x->s + 0.5) : 0;
    char *p = digits(b, x->h % 100, 2);
    *p++ = ':';
    p = digits(p, x->m % 100, 2);
    *p++ = ':';
    p = digits(p, (x->useSubsec ? ms / 1000 : (int)x->s) % 100, 2);
    if (x->useSubsec) {
        *p++ = '.';
        p = digits(p, ms % 1000, 3);
    }
    return (int)(p - b);
}

static bool fn_datetime(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    DateTime x;
    if (!is_date(ctx, call, argc, argv, &x)) return undated(ctx, call, out);
    dt_compute_ymd_hms(&x);
    char b[48];
    int n = fmt_ymd(b, &x);
    b[n++] = ' ';
    n += fmt_hms(b + n, &x);
    *out = text_result(ctx, b, (size_t)n);
    return true;
}

static bool fn_date(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    DateTime x;
    if (!is_date(ctx, call, argc, argv, &x)) return undated(ctx, call, out);
    dt_compute_ymd(&x);
    char b[24];
    int n = fmt_ymd(b, &x);
    *out = text_result(ctx, b, (size_t)n);
    return true;
}

static bool fn_time(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    DateTime x;
    if (!is_date(ctx, call, argc, argv, &x)) return undated(ctx, call, out);
    dt_compute_hms(&x);
    char b[24];
    int n = fmt_hms(b, &x);
    *out = text_result(ctx, b, (size_t)n);
    return true;
}

static int days_after_jan01(const DateTime *d) {
    DateTime j = *d;
    j.validJD = false;
    j.M = 1;
    j.D = 1;
    dt_compute_jd(&j);
    return (int)((d->iJD - j.iJD + 43200000) / 86400000);
}

static int days_after_monday(const DateTime *d) {
    return (int)(((d->iJD + 43200000) / 86400000) % 7);
}

static int days_after_sunday(const DateTime *d) {
    return (int)(((d->iJD + 129600000) / 86400000) % 7);
}

/* %.16g as SQLite's printf prints it (only %J needs it). */
static void put_g16(StrBuf *sb, double r) {
    Value fmt = v_text("%.16g", 5);
    Value args[2] = {fmt, v_real(r)};
    EvalCtx dummy = {0};
    Arena a;
    arena_init(&a, 256);
    dummy.arena = &a;
    Value out;
    if (fn_printf(&dummy, NULL, 2, args, &out) && out.type == VT_TEXT) sb_append(sb, out.u.s, out.n);
    arena_free(&a);
}

/* %02d and the like. */
static void put_int(StrBuf *sb, int v, int n) {
    static const int limit[] = {1, 10, 100, 1000, 10000};
    if (v < 0 || v >= limit[n]) {
        sb_printf(sb, "%0*d", n, v);
        return;
    }
    char b[8];
    sb_append(sb, b, (size_t)(digits(b, v, n) - b));
}

static bool fn_strftime(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    *out = v_null();
    if (argc == 0) return true;
    const char *f = arg_text(ctx, argv[0]);
    DateTime x;
    if (!f) return true;
    if (!is_date(ctx, call, argc - 1, argv + 1, &x)) return undated(ctx, call, out);
    dt_compute_jd(&x);
    dt_compute_ymd_hms(&x);
    StrBuf sb;
    sb_init(&sb);
    for (size_t i = 0; f[i]; i++) {
        if (f[i] != '%') {
            sb_putc(&sb, f[i]);
            continue;
        }
        char cf = f[++i];
        switch (cf) {
        case 'd': put_int(&sb, x.D, 2); break;
        case 'e': sb_printf(&sb, "%2d", x.D); break;
        case 'f': {
            double s = x.s;
            if (s > 59.999) s = 59.999;
            sb_printf(&sb, "%06.3f", s);
            break;
        }
        case 'F': sb_printf(&sb, "%04d-%02d-%02d", x.Y, x.M, x.D); break;
        case 'G':
        case 'g': {
            DateTime y = x;
            y.iJD += (3 - days_after_monday(&x)) * 86400000LL;
            y.validYMD = false;
            dt_compute_ymd(&y);
            if (cf == 'g') put_int(&sb, y.Y % 100, 2);
            else put_int(&sb, y.Y, 4);
            break;
        }
        case 'H': put_int(&sb, x.h, 2); break;
        case 'k': sb_printf(&sb, "%2d", x.h); break;
        case 'I':
        case 'l': {
            int h = x.h;
            if (h > 12) h -= 12;
            if (h == 0) h = 12;
            sb_printf(&sb, cf == 'I' ? "%02d" : "%2d", h);
            break;
        }
        case 'j': put_int(&sb, days_after_jan01(&x) + 1, 3); break;
        case 'J': put_g16(&sb, (double)x.iJD / 86400000.0); break;
        case 'm': put_int(&sb, x.M, 2); break;
        case 'M': put_int(&sb, x.m, 2); break;
        case 'p': sb_puts(&sb, x.h >= 12 ? "PM" : "AM"); break;
        case 'P': sb_puts(&sb, x.h >= 12 ? "pm" : "am"); break;
        case 'R': sb_printf(&sb, "%02d:%02d", x.h, x.m); break;
        case 's':
            if (x.useSubsec) sb_printf(&sb, "%.3f", (double)(x.iJD - 210866760000000LL) / 1000.0);
            else sb_printf(&sb, "%lld", (long long)(x.iJD / 1000 - 210866760000LL));
            break;
        case 'S': put_int(&sb, (int)x.s, 2); break;
        case 'T': sb_printf(&sb, "%02d:%02d:%02d", x.h, x.m, (int)x.s); break;
        case 'u':
        case 'w': {
            char c = (char)(days_after_sunday(&x) + '0');
            if (c == '0' && cf == 'u') c = '7';
            sb_putc(&sb, c);
            break;
        }
        case 'U': put_int(&sb, (days_after_jan01(&x) - days_after_sunday(&x) + 7) / 7, 2); break;
        case 'V': {
            DateTime y = x;
            y.iJD += (3 - days_after_monday(&x)) * 86400000LL;
            y.validYMD = false;
            dt_compute_ymd(&y);
            put_int(&sb, days_after_jan01(&y) / 7 + 1, 2);
            break;
        }
        case 'W': put_int(&sb, (days_after_jan01(&x) - days_after_monday(&x) + 7) / 7, 2); break;
        case 'Y': put_int(&sb, x.Y, 4); break;
        case '%': sb_putc(&sb, '%'); break;
        default: sb_free(&sb); return true; /* unknown: NULL */
        }
    }
    *out = text_result(ctx, sb.buf ? sb.buf : "", sb.len);
    sb_free(&sb);
    return true;
}

static bool fn_timediff(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    (void)argc;
    *out = v_null();
    DateTime d1, d2;
    if (!is_date(ctx, call, 1, &argv[0], &d1) || !is_date(ctx, call, 1, &argv[1], &d2)) return undated(ctx, call, out);
    dt_compute_ymd_hms(&d1);
    dt_compute_ymd_hms(&d2);
    char sign;
    int Y, M;
    if (d1.iJD >= d2.iJD) {
        sign = '+';
        Y = d1.Y - d2.Y;
        if (Y) {
            d2.Y = d1.Y;
            d2.validJD = false;
            dt_compute_jd(&d2);
        }
        M = d1.M - d2.M;
        if (M < 0) {
            Y--;
            M += 12;
        }
        if (M != 0) {
            d2.M = d1.M;
            d2.validJD = false;
            dt_compute_jd(&d2);
        }
        while (d1.iJD < d2.iJD) {
            M--;
            if (M < 0) {
                M = 11;
                Y--;
            }
            d2.M--;
            if (d2.M < 1) {
                d2.M = 12;
                d2.Y--;
            }
            d2.validJD = false;
            dt_compute_jd(&d2);
        }
        d1.iJD -= d2.iJD;
        d1.iJD += (int64_t)1486995408 * 100000;
    } else {
        sign = '-';
        Y = d2.Y - d1.Y;
        if (Y) {
            d2.Y = d1.Y;
            d2.validJD = false;
            dt_compute_jd(&d2);
        }
        M = d2.M - d1.M;
        if (M < 0) {
            Y--;
            M += 12;
        }
        if (M != 0) {
            d2.M = d1.M;
            d2.validJD = false;
            dt_compute_jd(&d2);
        }
        while (d1.iJD > d2.iJD) {
            M--;
            if (M < 0) {
                M = 11;
                Y--;
            }
            d2.M++;
            if (d2.M > 12) {
                d2.M = 1;
                d2.Y++;
            }
            d2.validJD = false;
            dt_compute_jd(&d2);
        }
        d1.iJD = d2.iJD - d1.iJD;
        d1.iJD += (int64_t)1486995408 * 100000;
    }
    dt_clear_ymd_hms_tz(&d1);
    dt_compute_ymd_hms(&d1);
    char b[64];
    int n = snprintf(b, sizeof b, "%c%04d-%02d-%02d %02d:%02d:%06.3f", sign, Y, M, d1.D - 1, d1.h, d1.m, d1.s);
    *out = text_result(ctx, b, (size_t)n);
    return true;
}

const FuncDef date_functions[] = {
    {"date", 0, -1, fn_date, false},           {"time", 0, -1, fn_time, false},
    {"datetime", 0, -1, fn_datetime, false},   {"julianday", 0, -1, fn_julianday, false},
    {"unixepoch", 0, -1, fn_unixepoch, false}, {"strftime", 0, -1, fn_strftime, false},
    {"timediff", 2, 2, fn_timediff, false},
};
const size_t n_date_functions = sizeof date_functions / sizeof date_functions[0];
