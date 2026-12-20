#include "value.h"
#include "util.h"
#include "vector.h"

#include <float.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

const char *value_type_name(ValueType t) {
    switch (t) {
    case VT_NULL: return "null";
    case VT_INT: return "integer";
    case VT_REAL: return "real";
    case VT_TEXT: return "text";
    case VT_BLOB: return "blob";
    case VT_VECTOR: return "vector";
    }
    return "null";
}

Value value_copy(Arena *a, Value v) {
    if (v.type == VT_TEXT || v.type == VT_BLOB) {
        v.u.s = arena_strndup(a, v.u.s, v.n);
    } else if (v.type == VT_VECTOR) {
        float *f = arena_alloc_raw(a, (size_t)v.n * sizeof(float) + 1);
        if (v.n) memcpy(f, v.u.v, (size_t)v.n * sizeof(float));
        v.u.v = f;
    }
    return v;
}

static bool is_space(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v';
}

static const uint64_t P10[20] = {1ULL,
                                 10ULL,
                                 100ULL,
                                 1000ULL,
                                 10000ULL,
                                 100000ULL,
                                 1000000ULL,
                                 10000000ULL,
                                 100000000ULL,
                                 1000000000ULL,
                                 10000000000ULL,
                                 100000000000ULL,
                                 1000000000000ULL,
                                 10000000000000ULL,
                                 100000000000000ULL,
                                 1000000000000000ULL,
                                 10000000000000000ULL,
                                 100000000000000000ULL,
                                 1000000000000000000ULL,
                                 10000000000000000000ULL};

/* 2^e as a double, e in the normal range [-1022, 1023]. */
static double pow2(int e) {
    uint64_t bits = (uint64_t)(1023 + e) << 52;
    double d;
    memcpy(&d, &bits, sizeof d);
    return d;
}

/* q * 2^e rounded once: q's low bit already holds the sticky bit and q
 * has at least 55 significant bits (or is exact), so the conversion to
 * double rounds to nearest even exactly as a correctly rounded parse. */
static double scaled(uint64_t q, int e) { return (double)q * pow2(e); }

/* w * 10^e10 correctly rounded, w != 0, for the cases exact 128-bit
 * integer arithmetic covers; false otherwise (caller uses strtod). */
static bool decimal_fast(uint64_t w, int e10, double *out) {
    int bw = 64 - __builtin_clzll(w);
    if (e10 >= 0) {
        if (e10 > 19) return false;
        unsigned __int128 nn = (unsigned __int128)w * P10[e10];
        uint64_t hi = (uint64_t)(nn >> 64), lo = (uint64_t)nn;
        if (!hi) {
            *out = (double)lo;
            return true;
        }
        int sh = 64 - __builtin_clzll(hi);
        uint64_t mask = sh == 64 ? ~0ULL : (1ULL << sh) - 1;
        *out = scaled((uint64_t)(nn >> sh) | ((lo & mask) != 0), sh);
        return true;
    }
    if (e10 < -19) return false;
    uint64_t d = P10[-e10];
    int bd = 64 - __builtin_clzll(d);
    /* shift so the quotient has 56–57 bits: round bit plus sticky room */
    int s = 56 + bd - bw;
    if (s < 0) s = 0;
    unsigned __int128 nn = (unsigned __int128)w << s;
    unsigned __int128 q = nn / d;
    uint64_t rem = (uint64_t)(nn - q * d);
    *out = scaled((uint64_t)q | (rem != 0), -s);
    return true;
}

size_t parse_double(const char *s, size_t n, double *out) {
    size_t i = 0;
    bool neg = false;
    if (i < n && (s[i] == '+' || s[i] == '-')) neg = s[i++] == '-';
    uint64_t w = 0;
    int nsig = 0, e10 = 0, ndig = 0;
    bool exact = true; /* false: a nonzero digit beyond 19 was dropped */
    for (; i < n && (unsigned char)(s[i] - '0') < 10; i++, ndig++) {
        if (nsig < 19) {
            w = w * 10 + (uint64_t)(s[i] - '0');
            nsig += w != 0;
        } else {
            e10++;
            if (s[i] != '0') exact = false;
        }
    }
    if (i < n && s[i] == '.') {
        size_t j = i + 1;
        for (; j < n && (unsigned char)(s[j] - '0') < 10; j++, ndig++) {
            if (nsig < 19) {
                w = w * 10 + (uint64_t)(s[j] - '0');
                nsig += w != 0;
                e10--;
            } else if (s[j] != '0') {
                exact = false;
            }
        }
        if (ndig) i = j;
    }
    if (!ndig) return 0;
    if (i < n && (s[i] == 'e' || s[i] == 'E')) {
        size_t j = i + 1;
        bool eneg = false;
        if (j < n && (s[j] == '+' || s[j] == '-')) eneg = s[j++] == '-';
        size_t ed = j;
        int ex = 0;
        for (; j < n && (unsigned char)(s[j] - '0') < 10; j++) {
            if (ex < 100000) ex = ex * 10 + (s[j] - '0');
        }
        if (j > ed) {
            i = j;
            e10 += eneg ? -ex : ex;
        }
    }
    double r;
    if (w == 0) {
        r = 0.0;
    } else if (!exact || !decimal_fast(w, e10, &r)) {
        char buf[64];
        char *tmp = i < sizeof buf ? buf : xmalloc(i + 1);
        memcpy(tmp, s, i);
        tmp[i] = 0;
        r = fabs(strtod(tmp, NULL));
        if (tmp != buf) free(tmp);
    }
    *out = neg ? -r : r;
    return i;
}

Value text_to_number(const char *s, size_t n, bool *whole) {
    size_t i = 0;
    while (i < n && is_space(s[i])) i++;
    size_t start = i;
    bool neg = false;
    if (i < n && (s[i] == '+' || s[i] == '-')) {
        neg = s[i] == '-';
        i++;
    }
    size_t dig_start = i;
    uint64_t acc = 0;
    bool overflow = false;
    while (i < n && s[i] >= '0' && s[i] <= '9') {
        unsigned d = (unsigned)(s[i] - '0');
        if (acc >= UINT64_MAX / 10 && (acc > UINT64_MAX / 10 || d > UINT64_MAX % 10)) overflow = true;
        else acc = acc * 10 + d;
        i++;
    }
    size_t int_digits = i - dig_start;
    bool is_real = false;
    size_t frac_digits = 0;
    if (i < n && s[i] == '.') {
        size_t j = i + 1;
        while (j < n && s[j] >= '0' && s[j] <= '9') j++;
        frac_digits = j - i - 1;
        if (int_digits || frac_digits) {
            is_real = true;
            i = j;
        }
    }
    if ((int_digits || frac_digits) && i < n && (s[i] == 'e' || s[i] == 'E')) {
        size_t j = i + 1;
        if (j < n && (s[j] == '+' || s[j] == '-')) j++;
        size_t ed = j;
        while (j < n && s[j] >= '0' && s[j] <= '9') j++;
        if (j > ed) {
            is_real = true;
            i = j;
        }
    }
    size_t end = i;
    while (i < n && is_space(s[i])) i++;
    if (whole) *whole = (int_digits || frac_digits) && i == n;
    if (!int_digits && !frac_digits) return v_int(0);
    if (!is_real && !overflow) {
        if (!neg && acc <= (uint64_t)INT64_MAX) return v_int((int64_t)acc);
        if (neg && acc <= (uint64_t)INT64_MAX + 1) {
            return v_int(acc == (uint64_t)INT64_MAX + 1 ? INT64_MIN : -(int64_t)acc);
        }
    }
    double r = 0;
    parse_double(s + start, end - start, &r);
    return v_real(r);
}

Value value_to_numeric(Value v) {
    switch (v.type) {
    case VT_INT:
    case VT_REAL:
    case VT_NULL: return v;
    case VT_TEXT:
    case VT_BLOB: return text_to_number(v.u.s, v.n, NULL);
    case VT_VECTOR: return v_int(0);
    }
    return v;
}

double value_as_real(Value v) {
    v = value_to_numeric(v);
    if (v.type == VT_INT) return (double)v.u.i;
    if (v.type == VT_REAL) return v.u.r;
    return 0.0;
}

/* Leading integer of text for CAST(... AS INTEGER): digits only, clamped. */
int64_t value_text_int(const char *s, size_t n) {
    size_t i = 0;
    while (i < n && (s[i] == ' ' || s[i] == '\t' || s[i] == '\n' || s[i] == '\r')) i++;
    bool neg = false;
    if (i < n && (s[i] == '+' || s[i] == '-')) neg = s[i++] == '-';
    uint64_t acc = 0;
    bool big = false;
    for (; i < n && s[i] >= '0' && s[i] <= '9'; i++) {
        unsigned d = (unsigned)(s[i] - '0');
        if (acc > (UINT64_MAX - d) / 10) big = true;
        else acc = acc * 10 + d;
    }
    if (neg) {
        if (big || acc > (uint64_t)INT64_MAX + 1) return INT64_MIN;
        return acc == (uint64_t)INT64_MAX + 1 ? INT64_MIN : -(int64_t)acc;
    }
    if (big || acc > (uint64_t)INT64_MAX) return INT64_MAX;
    return (int64_t)acc;
}

int64_t value_as_int_arg(Value v) {
    if (v.type == VT_TEXT || v.type == VT_BLOB) return value_text_int(v.u.s, v.n);
    return value_as_int(v);
}

int64_t value_as_int(Value v) {
    v = value_to_numeric(v);
    if (v.type == VT_INT) return v.u.i;
    if (v.type == VT_REAL) {
        double r = v.u.r;
        if (isnan(r)) return 0;
        if (r <= -9223372036854775808.0) return INT64_MIN;
        if (r >= 9223372036854775807.0) return INT64_MAX;
        return (int64_t)r;
    }
    return 0;
}

int value_truth(Value v) {
    switch (v.type) {
    case VT_NULL: return -1;
    case VT_INT: return v.u.i != 0;
    case VT_REAL: return v.u.r != 0.0;
    default: {
        Value n = value_to_numeric(v);
        return n.type == VT_INT ? n.u.i != 0 : n.u.r != 0.0;
    }
    }
}

static int type_rank(ValueType t) {
    switch (t) {
    case VT_NULL: return 0;
    case VT_INT:
    case VT_REAL: return 1;
    case VT_TEXT: return 2;
    case VT_BLOB: return 3;
    case VT_VECTOR: return 4;
    }
    return 0;
}

static int cmp_int_real(int64_t i, double r) {
    if (isnan(r)) return 1;
    if (r < -9223372036854775808.0) return 1;
    if (r >= 9223372036854775808.0) return -1;
    double d = (double)i;
    if (d < r) return -1;
    if (d > r) return 1;
    int64_t ri = (int64_t)r;
    if (i < ri) return -1;
    if (i > ri) return 1;
    double frac = r - (double)ri;
    return frac > 0 ? -1 : (frac < 0 ? 1 : 0);
}

int value_compare(Value a, Value b) {
    int ra = type_rank(a.type), rb = type_rank(b.type);
    if (ra != rb) return ra < rb ? -1 : 1;
    switch (a.type) {
    case VT_NULL: return 0;
    case VT_INT:
    case VT_REAL:
        if (a.type == VT_INT && b.type == VT_INT) {
            return a.u.i < b.u.i ? -1 : (a.u.i > b.u.i ? 1 : 0);
        }
        if (a.type == VT_REAL && b.type == VT_REAL) {
            return a.u.r < b.u.r ? -1 : (a.u.r > b.u.r ? 1 : 0);
        }
        if (a.type == VT_INT) return cmp_int_real(a.u.i, b.u.r);
        return -cmp_int_real(b.u.i, a.u.r);
    case VT_TEXT:
    case VT_BLOB: {
        size_t n = a.n < b.n ? a.n : b.n;
        int c = n ? memcmp(a.u.s, b.u.s, n) : 0;
        if (c) return c < 0 ? -1 : 1;
        return a.n < b.n ? -1 : (a.n > b.n ? 1 : 0);
    }
    case VT_VECTOR: {
        uint32_t n = a.n < b.n ? a.n : b.n;
        for (uint32_t i = 0; i < n; i++) {
            if (a.u.v[i] != b.u.v[i]) return a.u.v[i] < b.u.v[i] ? -1 : 1;
        }
        return a.n < b.n ? -1 : (a.n > b.n ? 1 : 0);
    }
    }
    return 0;
}

void format_real(StrBuf *sb, double r) {
    if (isnan(r)) {
        sb_puts(sb, "NaN");
        return;
    }
    if (isinf(r)) {
        sb_puts(sb, r < 0 ? "-Inf" : "Inf");
        return;
    }
    if (r == 0) {
        sb_puts(sb, "0.0");
        return;
    }
    /* SQLite 3.52+: 15 significant digits if they read back as r, else
     * 17. Its 17 digits come from rounding the first 19 digits of the
     * exact value one place at a time (19 -> 18 -> 17), which differs from
     * one correct rounding when the 18th digit is a 4 that the 19th rounds
     * up (1/3.0 -> 0.33333333333333332); checked with tools/realtext.py. */
    char buf[64];
    snprintf(buf, sizeof buf, "%.14e", r);
    /* subnormals: SQLite's check rejects 15 digits (~98% of them) */
    bool use15 = strtod(buf, NULL) == r && fabs(r) >= DBL_MIN;
    if (!use15) snprintf(buf, sizeof buf, "%.24e", r); /* glibc: exact digits */
    /* buf = [-]d[.ddd]e[+-]xx; collect the digits and the exponent */
    char digits[32];
    int nd = 0;
    const char *p = buf;
    bool neg = false;
    if (*p == '-') {
        neg = true;
        p++;
    }
    while (*p && *p != 'e') {
        if (*p >= '0' && *p <= '9' && nd < 30) digits[nd++] = *p;
        p++;
    }
    int exp10 = atoi(p + 1);
    if (!use15) {
        if (nd > 19) nd = 19;
        for (; nd > 17; nd--) {
            if (digits[nd - 1] < '5') continue;
            int j = nd - 2;
            while (j >= 0 && digits[j] == '9') digits[j--] = '0';
            if (j >= 0) {
                digits[j]++;
            } else { /* 99…9 rounds up to 100…0 */
                memmove(digits + 1, digits, (size_t)nd - 1);
                digits[0] = '1';
                exp10++;
            }
        }
    }
    while (nd > 1 && digits[nd - 1] == '0') nd--;
    if (neg) sb_putc(sb, '-');
    if (exp10 < -4 || exp10 >= 17) {
        sb_putc(sb, digits[0]);
        sb_putc(sb, '.');
        if (nd > 1) sb_append(sb, digits + 1, (size_t)nd - 1);
        else sb_putc(sb, '0');
        sb_printf(sb, "e%c%02d", exp10 < 0 ? '-' : '+', exp10 < 0 ? -exp10 : exp10);
        return;
    }
    if (exp10 < 0) {
        sb_puts(sb, "0.");
        for (int i = 0; i < -exp10 - 1; i++) sb_putc(sb, '0');
        sb_append(sb, digits, (size_t)nd);
        return;
    }
    int int_len = exp10 + 1;
    for (int i = 0; i < int_len; i++) sb_putc(sb, i < nd ? digits[i] : '0');
    sb_putc(sb, '.');
    if (nd > int_len) sb_append(sb, digits + int_len, (size_t)(nd - int_len));
    else sb_putc(sb, '0');
}

Value value_to_text(Arena *a, Value v) {
    if (v.type == VT_INT) { /* (no StrBuf: integers are converted often) */
        char buf[24];
        size_t n = fmt_i64(buf, v.u.i);
        return v_text(arena_strndup(a, buf, n), (uint32_t)n);
    }
    StrBuf sb;
    sb_init(&sb);
    switch (v.type) {
    case VT_NULL: return v;
    case VT_TEXT: return v;
    case VT_BLOB: return v_text(v.u.s, v.n);
    case VT_INT: break;
    case VT_REAL: format_real(&sb, v.u.r); break;
    case VT_VECTOR: vector_to_json(&sb, v.u.v, v.n); break;
    }
    Value t = v_text(arena_strndup(a, sb.buf ? sb.buf : "", sb.len), (uint32_t)sb.len);
    sb_free(&sb);
    return t;
}

static void json_real(StrBuf *sb, double r) {
    if (isnan(r)) {
        sb_puts(sb, "null");
    } else if (isinf(r)) {
        sb_puts(sb, r < 0 ? "-1e999" : "1e999");
    } else {
        format_real(sb, r);
    }
}

void value_to_json(StrBuf *sb, Value v) {
    static const char hex[] = "0123456789abcdef";
    switch (v.type) {
    case VT_NULL: sb_puts(sb, "null"); break;
    case VT_INT: sb_put_i64(sb, v.u.i); break;
    case VT_REAL: json_real(sb, v.u.r); break;
    case VT_TEXT: sb_json_string(sb, v.u.s, v.n); break;
    case VT_BLOB:
        sb_puts(sb, "{\"blob\": \"");
        sb_reserve(sb, (size_t)v.n * 2);
        for (uint32_t i = 0; i < v.n; i++) {
            unsigned char c = (unsigned char)v.u.s[i];
            sb->buf[sb->len++] = hex[c >> 4];
            sb->buf[sb->len++] = hex[c & 15];
        }
        sb->buf[sb->len] = 0;
        sb_puts(sb, "\"}");
        break;
    case VT_VECTOR:
        sb_puts(sb, "{\"vector\": [");
        for (uint32_t i = 0; i < v.n; i++) {
            if (i) sb_puts(sb, ", ");
            double d = v.u.v[i];
            if (isnan(d) || isinf(d)) sb_puts(sb, "null");
            else sb_printf(sb, "%.9g", d);
        }
        sb_puts(sb, "]}");
        break;
    }
}

int collation_find(const char *name, size_t n) {
    static const char *const names[] = {"BINARY", "NOCASE", "RTRIM"};
    for (int i = 0; i < 3; i++) {
        size_t l = strlen(names[i]);
        if (l != n) continue;
        size_t k = 0;
        while (k < n && (name[k] & ~0x20) == names[i][k]) k++;
        if (k == n) return i;
    }
    return -1;
}

const char *collation_name(int coll) {
    return coll == COLL_NOCASE ? "NOCASE" : coll == COLL_RTRIM ? "RTRIM" : "BINARY";
}

int value_compare_coll(Value a, Value b, int coll) {
    if (coll == COLL_BINARY || a.type != VT_TEXT || b.type != VT_TEXT) return value_compare(a, b);
    if (coll == COLL_NOCASE) { /* sqlite3StrICmp: ASCII letters folded, then length */
        uint32_t n = a.n < b.n ? a.n : b.n;
        for (uint32_t i = 0; i < n; i++) {
            unsigned char x = (unsigned char)a.u.s[i], y = (unsigned char)b.u.s[i];
            if (x >= 'A' && x <= 'Z') x = (unsigned char)(x + 32);
            if (y >= 'A' && y <= 'Z') y = (unsigned char)(y + 32);
            if (x != y) return x < y ? -1 : 1;
        }
        return a.n < b.n ? -1 : a.n > b.n;
    }
    uint32_t an = a.n, bn = b.n; /* RTRIM */
    while (an && a.u.s[an - 1] == ' ') an--;
    while (bn && b.u.s[bn - 1] == ' ') bn--;
    uint32_t n = an < bn ? an : bn;
    int c = n ? memcmp(a.u.s, b.u.s, n) : 0;
    if (c) return c < 0 ? -1 : 1;
    return an < bn ? -1 : an > bn;
}

Value value_coll_key(Arena *a, Value v, int coll) {
    if (coll == COLL_BINARY || v.type != VT_TEXT) return v;
    if (coll == COLL_RTRIM) {
        uint32_t n = v.n;
        while (n && v.u.s[n - 1] == ' ') n--;
        return v_text(v.u.s, n);
    }
    char *s = arena_alloc_raw(a, (size_t)v.n + 1);
    for (uint32_t i = 0; i < v.n; i++) {
        char c = v.u.s[i];
        s[i] = c >= 'A' && c <= 'Z' ? (char)(c + 32) : c;
    }
    return v_text(s, v.n);
}
