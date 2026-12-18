/* Codec: values and strings round-trip; truncated input fails safely. */
#include "codec.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

static int failures = 0;
#define CHECK(cond) \
    do { \
        if (!(cond)) { \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
            failures++; \
        } \
    } while (0)

int main(void) {
    Arena a;
    arena_init(&a, 4096);
    float vec[3] = {0.5f, -1.25f, 3e-7f};
    Value vals[7] = {v_null(), v_int(-42), v_real(0.1), v_text("héllo", 6), v_blob("\0\1\2", 3), {0}, v_int(INT64_MIN)};
    vals[5].type = VT_VECTOR;
    vals[5].n = 3;
    vals[5].u.v = vec;
    StrBuf sb = {0};
    enc_str(&sb, "name");
    enc_str(&sb, NULL);
    for (int i = 0; i < 7; i++) enc_value(&sb, vals[i]);
    enc_u32(&sb, 7);

    Dec d = {(const uint8_t *)sb.buf, (const uint8_t *)sb.buf + sb.len, true};
    char *s = dec_str(&d, &a);
    CHECK(s && strcmp(s, "name") == 0);
    CHECK(dec_str(&d, &a) == NULL && d.ok);
    Value out[7];
    for (int i = 0; i < 7; i++) out[i] = dec_value(&d, &a);
    CHECK(d.ok);
    CHECK(out[0].type == VT_NULL);
    CHECK(out[1].type == VT_INT && out[1].u.i == -42);
    CHECK(out[2].type == VT_REAL && out[2].u.r == 0.1);
    CHECK(out[3].type == VT_TEXT && out[3].n == 6 && memcmp(out[3].u.s, "héllo", 6) == 0);
    CHECK(out[4].type == VT_BLOB && out[4].n == 3 && memcmp(out[4].u.s, "\0\1\2", 3) == 0);
    CHECK(out[5].type == VT_VECTOR && out[5].n == 3 && out[5].u.v[1] == -1.25f && out[5].u.v[2] == 3e-7f);
    CHECK(out[6].type == VT_INT && out[6].u.i == INT64_MIN);
    CHECK(dec_u32(&d) == 7 && d.ok && d.p == d.end);

    /* every truncation fails without reading past the end */
    for (size_t cut = 0; cut < sb.len; cut++) {
        Dec t = {(const uint8_t *)sb.buf, (const uint8_t *)sb.buf + cut, true};
        dec_str(&t, &a);
        dec_str(&t, &a);
        for (int i = 0; i < 7; i++) dec_value(&t, &a);
        dec_u32(&t);
        CHECK(!t.ok);
    }
    sb_free(&sb);
    arena_free(&a);
    return failures ? 1 : 0;
}
