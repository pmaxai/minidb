/* decimal_quick and vector_from_json read numbers as strtod does, and a
 * vector's text read four numbers at a time (vecblocks.h) gives the floats
 * that reading them one by one gives. */
#include "../src/arena.h"
#include "../src/value.h"
#include "../src/vecblocks.h"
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

static uint64_t state = 5;
static uint64_t next(void) {
    state = state * 6364136223846793005ULL + 1442695040888963407ULL;
    return state >> 33;
}

/* One text both ways: if the blocks read it, one by one reads the same. */
static long blocks_read, blocks_left;
static void both_ways(Arena *a, const char *text, size_t n) {
    Value v;
    DbError err = {0};
    const bool ok = vector_from_json(a, text, n, &v, &err, 0); /* (one by one: main set the method) */
    if (n < 3 || text[0] != '[' || text[n - 1] != ']') return;
    const size_t count = vecblocks_count(text, n);
    float *f = malloc(sizeof(float) * (count + 1));
    if (vecblocks_numbers(text, n, f, count)) {
        blocks_read++;
        CHECK(ok && v.n == count && memcmp(f, v.u.v, sizeof(float) * count) == 0, "%.300s", text);
    } else {
        blocks_left++;
    }
    free(f);
}

static void blocks(void) {
    if (!vecblocks_there()) return; /* (not this processor) */
    Arena a;
    arena_init(&a, 1 << 16);
    char *text = malloc(1 << 20);
    for (int r = 0; r < 60000; r++) {
        const int d = 1 + (int)(next() % (r % 9 == 0 ? 900 : 40)), kind = (int)(next() % 11);
        size_t n = 0;
        text[n++] = '[';
        for (int i = 0; i < d; i++) {
            const double u = (double)next() / 2147483648.0 - 0.5;
            const double x = u * (kind == 1 ? 1e-4 : kind == 2 ? 1e7 : kind == 3 ? 1e-2 : 0.3);
            if (kind == 8) n += (size_t)sprintf(text + n, "%d", (int)(x * 1000));
            else n += (size_t)sprintf(text + n, kind == 4 ? "%.17g" : kind == 5 ? "%.3f" : kind == 6 ? "%g" : kind == 7 ? "%.12f" : kind == 10 ? "%.15f" : "%.9g", x);
            const int odd = (int)(next() % 500);
            static const char *const after[] = {" ", "e3", ".", "x", "1234567890123456789", "-", "\t", "e-2", "]", "["};
            if (odd < 10) n += (size_t)sprintf(text + n, "%s", after[odd]);
            if (i + 1 == d) break;
            text[n++] = ',';
            static const char *const before[] = {" ", ",", "  \t", "+", "-.5,.5,5.,-0,0.,00.5,.", "  ", " -", "- ", "--", "\n", " - ", "-"};
            if (kind == 9) text[n++] = ' ';
            else if (odd >= 20 && odd < 32) n += (size_t)sprintf(text + n, "%s", before[odd - 20]);
        }
        text[n++] = ']';
        arena_reset(&a);
        both_ways(&a, text, n);
    }
    CHECK(blocks_read > 30000 && blocks_left > 100, "%ld read, %ld left", blocks_read, blocks_left);
    /* every length of a number at every place of a piece's end, and of the text's */
    for (int len = 1; len <= 20; len++) {
        for (int lead = 0; lead < 70; lead += len < 4 ? 1 : 7) {
            size_t n = 0;
            text[n++] = '[';
            for (int i = 0; i < lead; i++) text[n++] = ' ';
            for (int i = 0; n < 2 * 2048 + 200; i++) {
                if (i) text[n++] = ',';
                for (int j = 0; j < len; j++) text[n++] = j == 1 && len > 2 ? '.' : (char)('0' + (i + j) % 10);
            }
            text[n++] = ']';
            arena_reset(&a);
            const long before = blocks_read;
            both_ways(&a, text, n);
            CHECK(blocks_read == before + 1, "numbers of %d characters behind %d blanks", len, lead);
        }
    }
    static const char *const plain[] = {"-0", "0", ".5", "5.", "0.", "  0.25", " -0.25", "9007199254740991", "9007199254740993", "0.000000000000001",
                                        "1234567.12345678", "-123456789012345", "00000000000000.5", "0000000000000000"};
    for (size_t i = 0; i < sizeof plain / sizeof *plain; i++) { /* each of these among others, in every place of four */
        for (int at = 0; at < 4; at++) {
            size_t n = 0;
            text[n++] = '[';
            for (int j = 0; j < 40; j++) n += (size_t)sprintf(text + n, "%s%s", j ? "," : "", j % 4 == at ? plain[i] : "0.125");
            text[n++] = ']';
            arena_reset(&a);
            const long before = blocks_read;
            both_ways(&a, text, n);
            CHECK(blocks_read == before + 1, "%s", plain[i]);
        }
    }
    free(text);
    arena_free(&a);
}

int main(void) {
    setenv("MINIDB_VECTOR_PARSE", "numbers", 1); /* vector_from_json one by one; the blocks are called apart */
    blocks();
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
#ifdef __x86_64__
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
