/* What the estimate's groups of lists (ivf_est_groups.c) rest on: products
 * with some rows of 8-bit vectors are the numbers the pass over all rows
 * gives, and the least key over the blocks of opened groups is the list
 * ivf_argmin finds when the other blocks hold +∞. */
#include "../src/ivf_est.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failed;
#define CHECK(c) \
    do { \
        if (!(c)) printf("line %d: %s\n", __LINE__, #c), failed = 1; \
    } while (0)

static uint64_t state = 11;
static uint64_t next(void) {
    state = state * 6364136223846793005ULL + 1442695040888963407ULL;
    return state >> 33;
}
static float unit(void) { return (float)next() / 2147483648.0f - 0.5f; }

static void some_rows(uint32_t dims, int n) {
    Arena a;
    arena_init(&a, 64 * 1024);
    float *x = malloc(sizeof(float) * (size_t)n * dims), *q = malloc(sizeof(float) * dims);
    for (size_t i = 0; i < (size_t)n * dims; i++) x[i] = unit();
    for (uint32_t i = 0; i < dims; i++) q[i] = unit();
    IvfBytes *b = ivf_bytes_make(x, n, dims, true);
    CHECK(b != NULL);
    float step, *all = malloc(sizeof(float) * (size_t)(n + 4)), *part = malloc(sizeof(float) * (size_t)(n + 4));
    const uint8_t *q8 = ivf_bytes_query(q, dims, &a, &step);
    ivf_bytes_dots(b, q8, step, &a, all);
    for (int m = 0; m <= n && m <= 150; m += m < 9 ? 1 : 47) { /* (every remainder of the kernel's four) */
        uint32_t *rows = malloc(sizeof(uint32_t) * (size_t)(m + 1));
        for (int i = 0; i < m; i++) rows[i] = (uint32_t)(next() % (uint64_t)n);
        ivf_bytes_dots_at(b, q8, step, rows, m, part);
        for (int i = 0; i < m; i++) CHECK(part[i] == all[rows[i]]);
        free(rows);
    }
    /* a copy of a row gives its number */
    IvfBytes *c = ivf_bytes_make(x, 3, dims, true);
    ivf_bytes_copy(c, 1, b, n - 1);
    ivf_bytes_dots(c, q8, step, &a, part);
    CHECK(part[1] == all[n - 1] && part[0] == all[0]);
    ivf_bytes_free(c);
    ivf_bytes_free(b);
    free(part);
    free(all);
    free(q);
    free(x);
    arena_free(&a);
}

/* n keys, of which only the lists of some blocks have one; ties on purpose. */
static void least_key(int n, int open_of_8) {
    const int pad = est_padded(n), blocks = pad / LANES;
    float *key = malloc(sizeof(float) * (size_t)pad), *flat = malloc(sizeof(float) * (size_t)pad);
    uint64_t *mask = calloc((size_t)blocks / 64 + 1, sizeof *mask);
    for (int b = 0; b < blocks; b++) {
        const bool open = b == 0 || (int)(next() % 8) < open_of_8;
        if (open) mask[b / 64] |= (uint64_t)1 << (b % 64);
        for (int c = b * LANES; c < (b + 1) * LANES; c++) {
            const float v = next() % 5 == 0 ? INFINITY : (float)(next() % 40); /* (a list read; few values: ties) */
            flat[c] = open ? v : INFINITY;
            key[c] = open ? v : -1; /* (what a block left out holds must not matter) */
        }
    }
    EstTree t = {.mask = mask};
    IvfEstQuery s = {.nlist = n, .key = key, .tree = &t};
    CHECK(est_least_key(&s) == ivf_argmin(flat, n));
    /* the blocks one after the other */
    int seen = 0, want = 0;
    for (int b = 0; b < blocks; b++) want += (int)(mask[b / 64] >> (b % 64) & 1);
    for (int c = est_block_from(mask, 0, pad); c < pad; c = est_block_from(mask, c + LANES, pad)) {
        CHECK(c % LANES == 0 && (mask[c / LANES / 64] >> (c / LANES % 64) & 1));
        seen++;
    }
    CHECK(seen == want);
    t.all = true; /* after the pass over all lists: every block */
    CHECK(est_blocks(&s) == NULL);
    memcpy(key, flat, sizeof(float) * (size_t)pad);
    CHECK(est_least_key(&s) == ivf_argmin(flat, n));
    free(mask);
    free(flat);
    free(key);
}

int main(void) {
    some_rows(384, 300);
    some_rows(64, 5);
    some_rows(100, 77);
    for (int round = 0; round < 200; round++) {
        least_key(16 + (int)(next() % 3000), 1 + round % 8);
        least_key(1 + (int)(next() % 40), 4);
    }
    /* no list has a key: list 0, as ivf_argmin says */
    float none[64];
    uint64_t first = 1;
    for (int i = 0; i < 64; i++) none[i] = INFINITY;
    EstTree t = {.mask = &first};
    IvfEstQuery s = {.nlist = 64, .key = none, .tree = &t};
    CHECK(est_least_key(&s) == 0);
    if (failed) return 1;
    return 0;
}
