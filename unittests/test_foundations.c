/* Unit tests for the foundation containers and value helpers.
 * Run with ./build.sh unit (built with sanitizers, so leaks fail too). */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "arena.h"
#include "hashmap.h"
#include "reader.h"
#include "strbuf.h"
#include "util.h"
#include "value.h"

static int failures = 0;
#define CHECK(cond) \
    do { \
        if (!(cond)) { \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
            failures++; \
        } \
    } while (0)

static void test_arena(void) {
    Arena a;
    arena_init(&a, 1024);
    char *p = arena_alloc(&a, 10);
    CHECK(p && ((uintptr_t)p % 16) == 0);
    for (int i = 0; i < 10; i++) CHECK(p[i] == 0);
    char *big = arena_alloc(&a, 100000); /* own block */
    memset(big, 7, 100000);
    for (int i = 0; i < 1000; i++) {
        int *x = arena_alloc(&a, sizeof(int));
        *x = i;
    }
    char *s = arena_strndup(&a, "hello", 5);
    CHECK(strcmp(s, "hello") == 0);
    char *g = arena_realloc(&a, s, 6, 12);
    CHECK(strcmp(g, "hello") == 0);
    arena_reset(&a);
    char *q = arena_alloc(&a, 16);
    CHECK(q != NULL);
    arena_free(&a);
}

static void test_vec(void) {
    VEC(int) v = {0};
    for (int i = 0; i < 1000; i++) vec_push(&v, i * 2);
    CHECK(v.len == 1000);
    CHECK(v.items[999] == 1998);
    CHECK(vec_pop(&v) == 1998);
    CHECK(v.len == 999);
    vec_clear(&v);
    CHECK(v.len == 0);
    vec_free(&v);
    CHECK(v.items == NULL);
}

static void test_hashmap(void) {
    HashMap m;
    hm_init(&m, true);
    char key[32];
    for (int i = 0; i < 500; i++) {
        snprintf(key, sizeof key, "Key%d", i);
        CHECK(hm_put(&m, key, strlen(key), (void *)(intptr_t)(i + 1)) == NULL);
    }
    CHECK(m.len == 500);
    void *v = NULL;
    CHECK(hm_get(&m, "KEY42", 5, &v) && (intptr_t)v == 43);
    CHECK(!hm_get(&m, "nokey", 5, &v));
    for (int i = 0; i < 500; i += 2) {
        snprintf(key, sizeof key, "key%d", i);
        CHECK(hm_remove(&m, key, strlen(key), NULL));
    }
    CHECK(m.len == 250);
    CHECK(!hm_get(&m, "key42", 5, &v));
    CHECK(hm_get(&m, "key43", 5, &v) && (intptr_t)v == 44);
    CHECK(hm_put(&m, "key43", 5, (void *)7) == (void *)44);
    size_t it = 0, count = 0;
    const HmEntry *e;
    while (hm_next(&m, &it, &e)) count++;
    CHECK(count == 250);
    hm_free(&m);

    HashMap em; /* empty key given as NULL, as an empty StrBuf does */
    hm_init(&em, false);
    hm_put(&em, NULL, 0, (void *)5);
    CHECK(hm_get(&em, NULL, 0, &v) && (intptr_t)v == 5);
    hm_free(&em);

    HashMap cs;
    hm_init(&cs, false);
    hm_put(&cs, "a", 1, (void *)1);
    CHECK(!hm_get(&cs, "A", 1, &v));
    hm_free(&cs);
}

static void test_strbuf(void) {
    StrBuf sb;
    sb_init(&sb);
    sb_puts(&sb, "ab");
    sb_printf(&sb, "%d-%s", 42, "x");
    CHECK(strcmp(sb_cstr(&sb), "ab42-x") == 0);
    sb_clear(&sb);
    sb_json_string(&sb, "a\"b\\c\n\x01", 7);
    CHECK(strcmp(sb_cstr(&sb), "\"a\\\"b\\\\c\\n\\u0001\"") == 0);
    sb_clear(&sb);
    const int64_t ints[] = {0, 1, -1, 9, 10, -10, 123456789, INT64_MAX, INT64_MIN, INT64_MIN + 1};
    for (size_t i = 0; i < sizeof ints / sizeof *ints; i++) {
        char want[32];
        snprintf(want, sizeof want, "%lld", (long long)ints[i]);
        sb_clear(&sb);
        sb_put_i64(&sb, ints[i]);
        CHECK(strcmp(sb_cstr(&sb), want) == 0);
    }
    sb_clear(&sb);
    for (int i = 0; i < 1000; i++) sb_printf(&sb, "%0300d", i);
    CHECK(sb.len == 300000);
    char *t = sb_take(&sb);
    CHECK(strlen(t) == 300000);
    free(t);
    sb_free(&sb);
}

static void check_real(double r, const char *want) {
    StrBuf sb;
    sb_init(&sb);
    format_real(&sb, r);
    if (strcmp(sb_cstr(&sb), want) != 0) {
        fprintf(stderr, "format_real(%.17g) = %s, want %s\n", r, sb_cstr(&sb), want);
        failures++;
    }
    sb_free(&sb);
}

static void test_values(void) {
    check_real(0.1, "0.1");
    check_real(100.0, "100.0");
    check_real(0.1 + 0.2, "0.30000000000000004");
    check_real(1e20, "1.0e+20");
    check_real(1e-7, "1.0e-07");
    check_real(1e16, "10000000000000000.0");
    check_real(1e17, "1.0e+17");
    check_real(-2.5, "-2.5");
    check_real(0.0001, "0.0001");
    check_real(-0.0, "0.0");

    bool whole;
    Value v = text_to_number(" 12 ", 4, &whole);
    CHECK(v.type == VT_INT && v.u.i == 12 && whole);
    v = text_to_number("2.5abc", 6, &whole);
    CHECK(v.type == VT_REAL && v.u.r == 2.5 && !whole);
    v = text_to_number("abc", 3, &whole);
    CHECK(v.type == VT_INT && v.u.i == 0 && !whole);
    v = text_to_number("9223372036854775808", 19, &whole);
    CHECK(v.type == VT_REAL);
    v = text_to_number("-9223372036854775808", 20, &whole);
    CHECK(v.type == VT_INT && v.u.i == INT64_MIN);
    v = text_to_number("1e3", 3, &whole);
    CHECK(v.type == VT_REAL && v.u.r == 1000.0);

    CHECK(value_compare(v_int(1), v_real(1.5)) < 0);
    CHECK(value_compare(v_real(2.0), v_int(2)) == 0);
    CHECK(value_compare(v_int(5), v_text("1", 1)) < 0);
    CHECK(value_compare(v_null(), v_int(-100)) < 0);
    CHECK(value_compare(v_text("a", 1), v_text("ab", 2)) < 0);
    CHECK(value_compare(v_int(INT64_MAX), v_real(9223372036854775807.0)) < 0);
}

static void test_text_position(void) {
    int l, c;
    text_position("ab\ncd", 4, 1, 1, &l, &c);
    CHECK(l == 2 && c == 2);
    text_position("\xc3\xa4x", 2, 3, 5, &l, &c);
    CHECK(l == 3 && c == 6);
}

int main(void) {
    test_arena();
    test_vec();
    test_hashmap();
    test_strbuf();
    test_values();
    test_text_position();
    if (failures) {
        fprintf(stderr, "%d failure(s)\n", failures);
        return 1;
    }
    return 0;
}
