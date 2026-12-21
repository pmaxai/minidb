/* bigmem: arrays keep their content when they move between the heap and
 * the temporary file; everything beyond the limit goes to the file. */
#include "bigmem.h"
#include "util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(c) \
    do { \
        if (!(c)) { \
            printf("%s:%d: %s\n", __FILE__, __LINE__, #c); \
            return 1; \
        } \
    } while (0)

static bool filled(const unsigned char *p, size_t n, unsigned seed) {
    for (size_t i = 0; i < n; i += 97) {
        if (p[i] != (unsigned char)(seed + i * 7)) return false;
    }
    return true;
}

static void fill(unsigned char *p, size_t n, unsigned seed) {
    for (size_t i = 0; i < n; i += 97) p[i] = (unsigned char)(seed + i * 7);
}

int main(void) {
    setenv("MINIDB_MEMORY", "2", 1);
    mem_set_path("/tmp/no-such-file.db");
    CHECK(!mem_full(1 << 20) && mem_full(3 << 20));
    enum { N = 40 };
    unsigned char *p[N] = {0};
    size_t n[N] = {0};
    unsigned r = 12345;
    for (int step = 0; step < 4000; step++) {
        r = r * 1103515245u + 12345u;
        int k = (int)(r >> 16) % N;
        size_t want = (size_t)(r >> 8) % (step % 3 ? 5000 : 700000);
        if (p[k]) CHECK(filled(p[k], n[k], (unsigned)k));
        if (step % 7 == 0) {
            mem_free(p[k]);
            p[k] = NULL;
            n[k] = 0;
            continue;
        }
        p[k] = mem_realloc(p[k], want + 1);
        CHECK(filled(p[k], want < n[k] ? want : n[k], (unsigned)k));
        n[k] = want;
        fill(p[k], want, (unsigned)k);
    }
    for (int k = 0; k < N; k++) mem_free(p[k]);
    CHECK(!mem_full(2 << 20)); /* all counted back */
    /* aligned blocks, in memory and in the file */
    void *b[4];
    for (int i = 0; i < 4; i++) {
        b[i] = big_alloc(1 << 20, 1 << 21);
        CHECK(((size_t)b[i] & ((1 << 21) - 1)) == 0);
        memset(b[i], i + 1, 1 << 20);
    }
    for (int i = 0; i < 4; i++) {
        CHECK(((unsigned char *)b[i])[(1 << 20) - 1] == i + 1);
        big_free(b[i], 1 << 20);
    }
    CHECK(!mem_full(2 << 20));
    VEC(int) v = {0};
    for (int i = 0; i < 500000; i++) big_vec_push(&v, i);
    for (int i = 0; i < 500000; i++) CHECK(v.items[i] == i);
    big_vec_free(&v);
    CHECK(!mem_full(2 << 20));
    return 0;
}
