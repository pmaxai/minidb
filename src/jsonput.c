/* SQL values written as JSON text at once, without a tree of them
 * (func_json.h): what json_object, json_array and the json_group_…
 * aggregates put together. */
#include "func_json.h"
#include "jsonv.h"
#include "textutil.h"

#include <math.h>
#include <string.h>

/* s between quotes: runs without anything to escape are copied whole. */
void json_put_text(StrBuf *sb, const char *s, size_t n) {
    sb_reserve(sb, n + 2);
    sb->buf[sb->len++] = '"';
    size_t from = 0;
    for (size_t i = 0; i < n; i++) {
        const unsigned char c = (unsigned char)s[i];
        if (c >= 0x20 && c != '"' && c != '\\') continue;
        sb_append(sb, s + from, i - from);
        jv_escape(sb, s + i, 1);
        from = i + 1;
    }
    sb_append(sb, s + from, n - from);
    sb_putc(sb, '"');
}

/* JSON has 15 digits of a real, a text 17: they are the same if it has no
 * more than 15. */
static bool few_digits(Value t) {
    int n = 0;
    for (uint32_t i = 0; i < t.n && t.u.s[i] != 'e'; i++) n += t.u.s[i] >= '0' && t.u.s[i] <= '9' && (n || t.u.s[i] != '0');
    return n <= 15;
}

bool json_put(StrBuf *sb, Arena *a, Value v, bool is_json) {
    switch (v.type) {
    case VT_NULL: sb_append(sb, "null", 4); return true;
    case VT_INT:
        sb_reserve(sb, 24);
        sb->len += fmt_i64(sb->buf + sb->len, v.u.i);
        return true;
    case VT_REAL: {
        if (isnan(v.u.r) || isinf(v.u.r)) return false;
        const Value t = value_to_text(a, v);
        if (!few_digits(t)) return false;
        sb_append(sb, t.u.s, t.n);
        return true;
    }
    case VT_TEXT:
        if (!is_json) json_put_text(sb, v.u.s, v.n);
        else if (memchr(v.u.s, '\n', v.n)) return false; /* (json_pretty's: written anew) */
        else sb_append(sb, v.u.s, v.n);
        return true;
    default: return false;
    }
}
