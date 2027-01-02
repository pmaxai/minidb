/* decimal_quick and vector_from_json read numbers as strtod does. */
#include "../src/arena.h"
#include "../src/value.h"
#include "../src/vector.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failed;
#define CHECK(c, ...) \
    do { \
        if (!(c)) printf("line %d: %s: ", __LINE__, #c), printf(__VA_ARGS__), printf("\n"), failed = 1; \
    } while (0)

int main(void) {
    srand(3);
    char buf[80];
    size_t quick = 0;
    for (int i = 0; i < 2000000; i++) {
        double v = ((double)rand() / RAND_MAX - 0.5) * pow(10, rand() % 12 - 6);
        int n = i % 3 == 0 ? snprintf(buf, 40, "%.*g", 1 + rand() % 17, v)
                : i % 3 == 1 ? snprintf(buf, 40, "%.*f", rand() % 14, v) : snprintf(buf, 40, "%d", rand() - RAND_MAX / 2);
        if (n > 39) n = 39;
        memset(buf + n, 0, sizeof buf - (size_t)n);
        buf[n] = i % 2 ? ',' : ']';
        double d = 0, e = strtod(buf, NULL);
        size_t len = decimal_quick(buf, 60, &d);
        CHECK(!len || (len == (size_t)n && memcmp(&d, &e, 8) == 0), "%s: %.17g, not %.17g (%zu of %d)", buf, d, e, len, n);
        quick += len > 0;
    }
#if defined(__x86_64__) || defined(__aarch64__)
    CHECK(quick > 1000000, "%zu", quick);
#endif
    static const char *const odd[] = {"", "-", ".", "-.", "1.2.3", "1e5", "1E-3", "--1", "+1", "1-2", "a", "1a", "12345678901234567", ". 5"};
    for (size_t i = 0; i < sizeof odd / sizeof *odd; i++) {
        memset(buf, 0, sizeof buf);
        strcpy(buf, odd[i]);
        double d;
        size_t len = decimal_quick(buf, 60, &d);
        CHECK(len == 0 || strcmp(odd[i], "1a") == 0, "%s: %zu", odd[i], len);
    }
    static const struct {
        const char *text;
        int n; /* -1: malformed */
        float last;
    } vec[] = {{"[]", 0, 0}, {" [ ] ", 0, 0}, {"[1]", 1, 1}, {"[1,2,3]", 3, 3}, {" [ 1 ,\t2.5 , -3e2 ] ", 3, -300}, {"[.5,5.]", 2, 5},
               {"[0.1234567,-0.00001234567890123,1e-5]", 3, 1e-5f}, {"[1,]", -1, 0}, {"[,1]", -1, 0}, {"[1 2]", -1, 0}, {"[1", -1, 0},
               {"1]", -1, 0}, {"[1]x", -1, 0}, {"[1.2.3]", -1, 0}, {"[1e999]", -1, 0}, {"[nan]", -1, 0}, {"[--1]", -1, 0}, {"", -1, 0},
               {"[123456789012345678901234567890]", 1, 123456789012345678901234567890.0f}, {"[-0]", 1, -0.0f}};
    Arena a;
    arena_init(&a, 1024);
    for (size_t i = 0; i < sizeof vec / sizeof *vec; i++) {
        for (int pad = 0; pad < 2; pad++) { /* (alone, and with room behind it) */
            size_t n = strlen(vec[i].text) + (pad ? 40 : 0);
            char *s = malloc(n + 1);
            memset(s, ' ', n);
            memcpy(s, vec[i].text, strlen(vec[i].text));
            Value v;
            DbError err = {0};
            bool ok = vector_from_json(&a, s, n, &v, &err, 0);
            CHECK(ok == (vec[i].n >= 0) && (!ok || ((int)v.n == vec[i].n && (!v.n || memcmp(&v.u.v[v.n - 1], &vec[i].last, 4) == 0))),
                  "'%s'", vec[i].text);
            free(s);
        }
    }
    /* longer than the short buffer inside */
    char *s = malloc(3000 * 8 + 3), *p = s;
    *p++ = '[';
    for (int i = 0; i < 3000; i++) p += sprintf(p, "%s%d.5", i ? "," : "", i);
    *p++ = ']';
    Value v;
    DbError err = {0};
    CHECK(vector_from_json(&a, s, (size_t)(p - s), &v, &err, 0) && v.n == 3000 && v.u.v[1023] == 1023.5f && v.u.v[1024] == 1024.5f &&
              v.u.v[2999] == 2999.5f, "long");
    free(s);
    arena_free(&a);
    return failed;
}
