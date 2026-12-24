/* printf() / format(): SQLite's own printf (reference/sqlite-doc/
 * printf.html), rebuilt from its documented behaviour: flags - + space 0
 * # ! ',', width and precision (also '*'), length letters ignored, types
 * d i u x X o p f e E g G c s z q Q w %, n (prints nothing); floats with
 * at most 16 significant digits (26 with '!'); an unknown type ends the
 * output. Arguments convert as sqlite3_value_int64 / _double / _text do.
 *
 * Ownership: the result text lives in the statement arena. */
#include "func_more.h"

#include "strbuf.h"
#include "util.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct PfArgs {
    int n, used;
    const Value *v;
    Arena *a;
} PfArgs;

static int64_t pf_int(PfArgs *p) {
    return p->used < p->n ? value_as_int_arg(p->v[p->used++]) : 0;
}

static double pf_double(PfArgs *p) {
    return p->used < p->n ? value_as_real(p->v[p->used++]) : 0.0;
}

/* The argument as C text (up to a NUL byte), NULL for SQL NULL or none. */
static const char *pf_text(PfArgs *p, size_t *len) {
    if (p->used >= p->n) return NULL;
    Value v = p->v[p->used++];
    if (v.type == VT_NULL) return NULL;
    v = value_to_text(p->a, v);
    const char *nul = memchr(v.u.s, 0, v.n);
    *len = nul ? (size_t)(nul - v.u.s) : v.n;
    return v.u.s;
}

/* A double's decimal digits as SQLite's sqlite3FpDecode makes them:
 * 18-19 significant digits, rounded to iRound digits (iRound ≤ 0: to
 * −iRound places after the point) and at most mxRound, trailing zeros
 * dropped. z = digits, iDP = position of the decimal point. */
typedef struct FpDec {
    char sign;   /* '+' or '-' */
    int special; /* 1 = infinity, 2 = NaN */
    int n, iDP;
    char buf[48];
    const char *z;
} FpDec;

/* r > 0 to so many places after the point, where neither its 18 digits nor a
 * tie can matter: the digits of an integer. */
static bool fp_quick(FpDec *p, double r, int places) {
    static const double ten[] = {1e0, 1e1, 1e2, 1e3, 1e4, 1e5, 1e6, 1e7, 1e8, 1e9, 1e10, 1e11, 1e12, 1e13, 1e14, 1e15};
    if (places > 15) return false;
    const double x = r * ten[places];
    if (!(x < 1e15)) return false;
    uint64_t k = (uint64_t)x;
    const double rest = x - (double)k;
    if (fabs(rest - 0.5) <= x * 1e-15 + 1e-12) return false;
    k += rest > 0.5;
    if (!k) return false;
    char *z = p->buf + sizeof p->buf;
    int n = 0;
    for (; k; k /= 10, n++) *--z = (char)('0' + k % 10);
    p->iDP = n - places;
    while (n > 1 && z[n - 1] == '0') n--;
    p->n = n;
    p->z = z;
    return true;
}

static void fp_decode(FpDec *p, double r, int iRound, int mxRound) {
    p->special = 0;
    if (r < 0) {
        p->sign = '-';
        r = -r;
    } else if (r == 0) {
        p->sign = '+';
        p->n = 1;
        p->iDP = 1;
        p->z = "0";
        return;
    } else {
        p->sign = '+';
    }
    if (isinf(r) || isnan(r)) {
        p->special = isnan(r) ? 2 : 1;
        p->n = p->iDP = 0;
        p->z = "";
        return;
    }
    if (iRound <= 0 && fp_quick(p, r, -iRound)) return;
    /* SQLite's digits: v = round(r · 10^k) with k = ⌊18 − e·log10 2⌋ for
     * r = m · 2^e (1 ≤ m < 2): 18 or 19 digits, fixed by the binary
     * exponent (sqlite3FpDecode); glibc's %e rounds them exactly */
    int ex;
    (void)frexp(r, &ex);
    int k = (int)floor(18.0 - (double)(ex - 1) * 0.30102999566398119521);
    char tmp[64];
    snprintf(tmp, sizeof tmp, "%.20e", r);
    const char *ep = strchr(tmp, 'e');
    int e10 = ep ? atoi(ep + 1) : 0;
    int ndig = e10 + 1 + k;
    if (ndig < 1) ndig = 1;
    if (ndig > 21) ndig = 21;
    snprintf(tmp, sizeof tmp, "%.*e", ndig - 1, r);
    int st = 4, n = 0;
    const char *s = tmp;
    for (; *s && *s != 'e'; s++) {
        if (*s >= '0' && *s <= '9') p->buf[st + n++] = *s;
    }
    p->iDP = (*s == 'e' ? atoi(s + 1) : 0) + 1;
    char *z = p->buf + st;
    if (iRound <= 0) {
        iRound = p->iDP - iRound;
        if (iRound == 0 && z[0] >= '5') {
            iRound = 1;
            p->buf[--st] = '0';
            z = p->buf + st;
            n++;
            p->iDP++;
        }
    }
    if (iRound > 0 && (iRound < n || n > mxRound)) {
        if (iRound > mxRound) iRound = mxRound;
        int nn = iRound;
        /* an exact tie (5 then zeros) rounds up, except when two or more
         * integer digits are dropped: SQLite's scaled product lands just
         * below the tie there (observed: 1500 → 1e+03, 15 → 2e+01) */
        bool tie = z[iRound] == '5';
        for (int x = iRound + 1; tie && x < n; x++) tie = z[x] == '0';
        if (z[iRound] > '5' || (z[iRound] == '5' && !(tie && p->iDP - iRound >= 2))) {
            int j = iRound - 1;
            for (;;) {
                z[j]++;
                if (z[j] <= '9') break;
                z[j] = '0';
                if (j == 0) {
                    p->buf[--st] = '1';
                    nn++;
                    p->iDP++;
                    break;
                }
                j--;
            }
        }
        n = nn;
        z = p->buf + st;
    }
    while (n > 1 && z[n - 1] == '0') n--;
    p->n = n;
    p->z = z;
}

enum { T_INVALID, T_DECIMAL, T_RADIX, T_FLOAT, T_EXP, T_GENERIC, T_STRING, T_CHARX, T_ESC_Q, T_ESC_QQ, T_ESC_W,
       T_PERCENT, T_SIZE };

typedef struct FmtInfo {
    char c;
    int base;
    bool sign;
    int type;
    int charset; /* offset into DIGITS */
    int prefix;  /* offset into PREFIX (0 = none) */
} FmtInfo;

static const char DIGITS[] = "0123456789ABCDEF0123456789abcdef";
static const char PREFIX[] = "-x0\0X0";
static const FmtInfo FMT[] = {
    {'d', 10, true, T_DECIMAL, 0, 0},  {'s', 0, false, T_STRING, 0, 0},    {'g', 0, true, T_GENERIC, 30, 0},
    {'z', 0, false, T_STRING, 0, 0},   {'q', 0, false, T_ESC_Q, 0, 0},     {'Q', 0, false, T_ESC_QQ, 0, 0},
    {'w', 0, false, T_ESC_W, 0, 0},    {'c', 0, false, T_CHARX, 0, 0},     {'o', 8, false, T_RADIX, 0, 2},
    {'u', 10, false, T_DECIMAL, 0, 0}, {'x', 16, false, T_RADIX, 16, 1},   {'X', 16, false, T_RADIX, 0, 4},
    {'f', 0, true, T_FLOAT, 0, 0},     {'e', 0, true, T_EXP, 30, 0},       {'E', 0, true, T_EXP, 14, 0},
    {'G', 0, true, T_GENERIC, 14, 0},  {'i', 10, true, T_DECIMAL, 0, 0},   {'n', 0, false, T_SIZE, 0, 0},
    {'%', 0, false, T_PERCENT, 0, 0},  {'p', 16, false, T_RADIX, 0, 1},
};

#define PF_LIMIT 2147483647

static void pad(StrBuf *sb, long long n, char c) {
    for (long long i = 0; i < n; i++) sb_putc(sb, c);
}

/* The formatted text into sb; false when it would pass the text limit. */
static bool pf_format(StrBuf *sb, const char *fmt, size_t flen, PfArgs *args) {
    const char *end = fmt + flen;
    char buf[400];
    for (; fmt < end; fmt++) {
        char c = *fmt;
        if (c != '%') {
            const char *q = memchr(fmt, '%', (size_t)(end - fmt));
            if (!q) q = end;
            sb_append(sb, fmt, (size_t)(q - fmt));
            fmt = q - 1;
            continue;
        }
        if (++fmt >= end) {
            sb_putc(sb, '%');
            break;
        }
        c = *fmt;
        bool left = false, alt = false, alt2 = false, zeropad = false, done = false;
        char prefix_flag = 0, thousand = 0;
        long long width = 0;
        long long precision = -1;
        do {
            switch (c) {
            case '-': left = true; break;
            case '+': prefix_flag = '+'; break;
            case ' ': prefix_flag = ' '; break;
            case '#': alt = true; break;
            case '!': alt2 = true; break;
            case '0': zeropad = true; break;
            case ',': thousand = ','; break;
            case 'l':
                c = ++fmt < end ? *fmt : 0;
                if (c == 'l') c = ++fmt < end ? *fmt : 0;
                done = true;
                break;
            case '1': case '2': case '3': case '4': case '5': case '6': case '7': case '8': case '9': {
                unsigned long long wx = (unsigned long long)(c - '0');
                while ((c = ++fmt < end ? *fmt : 0) >= '0' && c <= '9') {
                    if (wx < 0x100000000ull) wx = wx * 10 + (unsigned long long)(c - '0');
                }
                width = (long long)(wx & 0x7fffffff);
                if (c != '.' && c != 'l') done = true;
                else fmt--;
                break;
            }
            case '*': {
                long long w = (int32_t)(uint32_t)pf_int(args); /* (an int in SQLite) */
                if (w < 0) {
                    left = true;
                    w = w >= -2147483647 ? -w : 0;
                }
                width = w > PF_LIMIT ? PF_LIMIT : w;
                char nx = fmt + 1 < end ? fmt[1] : 0;
                if (nx != '.' && nx != 'l') {
                    c = ++fmt < end ? *fmt : 0;
                    done = true;
                }
                break;
            }
            case '.': {
                c = ++fmt < end ? *fmt : 0;
                if (c == '*') {
                    long long pr = (int32_t)(uint32_t)pf_int(args);
                    if (pr < 0) pr = pr >= -2147483647 ? -pr : -1;
                    precision = pr > PF_LIMIT ? PF_LIMIT : pr;
                    c = ++fmt < end ? *fmt : 0;
                } else {
                    unsigned long long px = 0;
                    while (c >= '0' && c <= '9') {
                        if (px < 0x100000000ull) px = px * 10 + (unsigned long long)(c - '0');
                        c = ++fmt < end ? *fmt : 0;
                    }
                    precision = (long long)(px & 0x7fffffff);
                }
                if (c == 'l') fmt--;
                else done = true;
                break;
            }
            default: done = true; break;
            }
        } while (!done && (c = ++fmt < end ? *fmt : 0) != 0);
        const FmtInfo *info = NULL;
        for (size_t i = 0; i < sizeof FMT / sizeof FMT[0]; i++) {
            if (FMT[i].c == c && c) {
                info = &FMT[i];
                break;
            }
        }
        if (!info) return true; /* unknown type: the output stops here */
        bool fp = info->type == T_FLOAT || info->type == T_EXP || info->type == T_GENERIC;
        if (fp && precision > 100000000) precision = 100000000; /* SQLITE_FP_PRECISION_LIMIT */
        /* trailing zeros dropped (%g/%G without '#', or '!'): a precision
         * past every double's digits changes nothing */
        if (fp && ((info->type == T_GENERIC && !alt) || (info->type != T_GENERIC && alt2)) && precision > 1200) {
            precision = 1200;
        }
        bool counts = info->type == T_DECIMAL || info->type == T_RADIX || fp ||
                      info->type == T_CHARX; /* (for strings the precision is a maximum) */
        if (info->type != T_SIZE && (width > MAX_TEXT_BYTES || (counts && precision > (long long)MAX_TEXT_BYTES))) {
            return false;
        }
        const char *out = buf; /* the converted text */
        char *ext = NULL;      /* (a larger buffer when needed) */
        long long length = 0;
        switch (info->type) {
        case T_DECIMAL:
        case T_RADIX: {
            if (info->type == T_RADIX) thousand = 0;
            unsigned long long lv;
            char prefix = 0;
            if (info->sign) {
                int64_t v = pf_int(args);
                if (v < 0) {
                    lv = ~(unsigned long long)v + 1;
                    prefix = '-';
                } else {
                    lv = (unsigned long long)v;
                    prefix = prefix_flag;
                }
            } else {
                lv = (unsigned long long)pf_int(args);
            }
            if (lv == 0) alt = false;
            if (zeropad && precision < width - (prefix != 0)) precision = width - (prefix != 0);
            long long nout = precision + 10 + (thousand ? precision / 3 : 0);
            if (nout < (long long)sizeof buf) nout = (long long)sizeof buf;
            char *zo = buf;
            if (nout > (long long)sizeof buf) zo = ext = xmalloc((size_t)nout);
            char *bp = zo + nout - 1;
            const char *cset = DIGITS + info->charset;
            int base = info->base;
            do {
                *(--bp) = cset[lv % (unsigned)base];
                lv /= (unsigned)base;
            } while (lv > 0);
            length = (zo + nout - 1) - bp;
            while (precision > length) {
                *(--bp) = '0';
                length++;
            }
            if (thousand) {
                long long nn = (length - 1) / 3, ix = (length - 1) % 3 + 1;
                bp -= nn;
                for (long long idx = 0; nn > 0; idx++) {
                    bp[idx] = bp[idx + nn];
                    ix--;
                    if (ix == 0) {
                        bp[++idx] = thousand;
                        nn--;
                        ix = 3;
                    }
                }
            }
            if (prefix) *(--bp) = prefix;
            if (alt && info->prefix) {
                for (const char *pre = PREFIX + info->prefix; *pre; pre++) *(--bp) = *pre;
            }
            length = (zo + nout - 1) - bp;
            out = bp;
            break;
        }
        case T_FLOAT:
        case T_EXP:
        case T_GENERIC: {
            int xtype = info->type;
            double rv = pf_double(args);
            if (precision < 0) precision = 6;
            if (precision > 100000000) precision = 100000000;
            int iRound = xtype == T_FLOAT ? -(int)precision : xtype == T_GENERIC ? (precision ? (int)precision : 1)
                                                                                 : (int)precision + 1;
            if (xtype == T_GENERIC && precision == 0) precision = 1;
            FpDec s;
            fp_decode(&s, rv, iRound, alt2 ? 26 : 16);
            char prefix;
            if (s.special) {
                if (s.special == 2) {
                    out = zeropad ? "null" : "NaN";
                    length = (long long)strlen(out);
                    break;
                }
                if (zeropad) {
                    s.z = "9";
                    s.iDP = 1000;
                    s.n = 1;
                } else {
                    memcpy(buf, "-Inf", 5);
                    out = buf;
                    if (s.sign == '-') {
                    } else if (prefix_flag) {
                        buf[0] = prefix_flag;
                    } else {
                        out++;
                    }
                    length = (long long)strlen(out);
                    break;
                }
            }
            if (s.sign == '-') {
                prefix = alt && !prefix_flag && xtype == T_FLOAT && s.iDP <= iRound ? 0 : '-';
            } else {
                prefix = prefix_flag;
            }
            long long e2;
            bool rtz;
            if (xtype == T_GENERIC) {
                precision--;
                rtz = !alt;
                long long ex = s.iDP - 1;
                if (ex < -4 || ex > precision) {
                    xtype = T_EXP;
                } else {
                    precision = precision - ex;
                    xtype = T_FLOAT;
                }
            } else {
                rtz = alt2;
            }
            e2 = xtype == T_EXP ? 0 : s.iDP - 1;
            long long need = (e2 > 0 ? e2 : 0) + precision + width + 15;
            if (thousand && e2 > 0) need += (e2 + 2) / 3;
            char *zo = buf;
            if (need > (long long)sizeof buf - 8) zo = ext = xmalloc((size_t)need + 8);
            char *bp = zo;
            bool dp = precision > 0 || alt || alt2;
            if (prefix) *bp++ = prefix;
            int j = 0;
            if (e2 < 0) {
                *bp++ = '0';
            } else {
                for (; e2 >= 0; e2--) {
                    *bp++ = j < s.n ? s.z[j++] : '0';
                    if (thousand && e2 % 3 == 0 && e2 > 1) *bp++ = ',';
                }
            }
            if (dp) *bp++ = '.';
            for (e2++; e2 < 0 && precision > 0; precision--, e2++) *bp++ = '0';
            while (precision-- > 0) *bp++ = j < s.n ? s.z[j++] : '0';
            if (rtz && dp) {
                while (bp[-1] == '0') *(--bp) = 0;
                if (bp[-1] == '.') {
                    if (alt2) *bp++ = '0';
                    else *(--bp) = 0;
                }
            }
            if (xtype == T_EXP) {
                int ex = s.iDP - 1;
                *bp++ = DIGITS[info->charset];
                if (ex < 0) {
                    *bp++ = '-';
                    ex = -ex;
                } else {
                    *bp++ = '+';
                }
                if (ex >= 100) {
                    *bp++ = (char)(ex / 100 + '0');
                    ex %= 100;
                }
                *bp++ = (char)(ex / 10 + '0');
                *bp++ = (char)(ex % 10 + '0');
            }
            *bp = 0;
            length = bp - zo;
            if (zeropad && !left && length < width) {
                long long npad = width - length;
                for (long long i = width; i >= npad; i--) zo[i] = zo[i - npad];
                long long i = prefix != 0;
                while (npad--) zo[i++] = '0';
                length = width;
            }
            out = zo;
            break;
        }
        case T_SIZE: length = width = 0; break;
        case T_PERCENT:
            buf[0] = '%';
            length = 1;
            break;
        case T_CHARX: {
            size_t tl = 0;
            const char *t = pf_text(args, &tl);
            length = 1;
            if (t) {
                const char *te = t + tl;
                char ch = t < te ? *t++ : 0;
                buf[0] = ch;
                if ((ch & 0xc0) == 0xc0) {
                    while (length < 4 && t < te && (*t & 0xc0) == 0x80) buf[length++] = *t++;
                }
            } else {
                buf[0] = 0;
            }
            if (precision > 1) {
                width -= precision - 1;
                if (width > 1 && !left) {
                    pad(sb, width - 1, ' ');
                    width = 0;
                }
                if ((long long)sb->len + length * precision > (long long)MAX_TEXT_BYTES) return false;
                for (long long i = 1; i < precision; i++) sb_append(sb, buf, (size_t)length);
            }
            out = buf;
            alt2 = true;
            goto adjust_utf8;
        }
        case T_STRING: {
            size_t tl = 0;
            const char *t = pf_text(args, &tl);
            if (!t) t = "";
            out = t;
            if (precision >= 0) {
                if (alt2) {
                    const unsigned char *z = (const unsigned char *)t, *ze = z + tl;
                    while (precision-- > 0 && z < ze) {
                        z++;
                        while (z < ze && (*z & 0xc0) == 0x80) z++;
                    }
                    length = (const char *)z - t;
                } else {
                    length = precision < (long long)tl ? precision : (long long)tl;
                }
            } else {
                length = (long long)tl;
            }
            goto adjust_utf8;
        }
        case T_ESC_Q:
        case T_ESC_QQ:
        case T_ESC_W: {
            char q = info->type == T_ESC_W ? '"' : '\'';
            size_t tl = 0;
            const char *t = pf_text(args, &tl);
            bool isnull = t == NULL;
            if (isnull) {
                t = info->type == T_ESC_QQ ? "NULL" : "(NULL)";
                tl = strlen(t);
            }
            long long k = precision;
            size_t i = 0;
            long long nq = 0;
            for (; k != 0 && i < tl; i++, k--) {
                char ch = t[i];
                if (ch == q) nq++;
                if (alt2 && (ch & 0xc0) == 0xc0) {
                    while (i + 1 < tl && (t[i + 1] & 0xc0) == 0x80) i++;
                }
            }
            bool quote = !isnull && info->type == T_ESC_QQ;
            long long need = (long long)i + nq + 3;
            char *zo = buf;
            if (need > (long long)sizeof buf) zo = ext = xmalloc((size_t)need);
            long long jj = 0;
            if (quote) zo[jj++] = q;
            for (size_t x = 0; x < i; x++) {
                zo[jj++] = t[x];
                if (t[x] == q) zo[jj++] = q;
            }
            if (quote) zo[jj++] = q;
            length = jj;
            out = zo;
            goto adjust_utf8;
        }
        default: return true;
        adjust_utf8:
            if (alt2 && width > 0) {
                for (long long ii = length - 1; ii >= 0; ii--) {
                    if ((out[ii] & 0xc0) == 0x80) width++;
                }
            }
            break;
        }
        if ((long long)sb->len + length + (width > length ? width - length : 0) > (long long)MAX_TEXT_BYTES) {
            free(ext);
            return false;
        }
        width -= length;
        if (width > 0) {
            if (!left) pad(sb, width, ' ');
            sb_append(sb, out, (size_t)length);
            if (left) pad(sb, width, ' ');
        } else {
            sb_append(sb, out, (size_t)length);
        }
        free(ext);
    }
    return true;
}

bool fn_printf(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    if (argc < 1 || argv[0].type == VT_NULL) {
        *out = v_null();
        return true;
    }
    Value f = value_to_text(ctx->arena, argv[0]);
    const char *nul = memchr(f.u.s, 0, f.n); /* (a C string to SQLite) */
    if (f.n == 0 || nul == f.u.s) { /* an empty format: SQLite answers NULL */
        *out = v_null();
        return true;
    }
    PfArgs args = {argc - 1, 0, argv + 1, ctx->arena};
    StrBuf sb;
    sb_init(&sb);
    bool ok = pf_format(&sb, f.u.s, nul ? (size_t)(nul - f.u.s) : f.n, &args);
    (void)call;
    if (!ok) { /* too big: SQLite's printf answers NULL */
        sb_free(&sb);
        *out = v_null();
        return true;
    }
    if (!sb.buf) { /* nothing appended at all (e.g. a bad conversion first): SQLite answers NULL */
        *out = v_null();
        return true;
    }
    *out = v_text(arena_strndup(ctx->arena, sb.buf, sb.len), (uint32_t)sb.len);
    sb_free(&sb);
    return true;
}

bool fn_printf_text(Arena *a, const char *fmt, Value arg, StrBuf *sb) {
    PfArgs args = {1, 0, &arg, a};
    return pf_format(sb, fmt, strlen(fmt), &args);
}
