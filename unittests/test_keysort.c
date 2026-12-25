/* key_sort against qsort with a comparison of the values: random rows of
 * values that are hard to tell apart by 8 bytes, in the order of an index
 * (colidx_sort) and in those of ORDER BY (DESC, NULLS FIRST / LAST,
 * collations). */
#include "colindex_int.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint64_t state = 88172645463325252ull;
static uint32_t rnd(uint32_t n) {
    state ^= state << 13;
    state ^= state >> 7;
    state ^= state << 17;
    return (uint32_t)(state >> 20) % n;
}

static char texts[64][200];
static float vecs[4][2] = {{1, 2}, {1, 3}, {1, 2}, {0, 9}};

static Value value(int kind) {
    static const char *const heads[] = {"", "a", "https://example.com/item/", "ABCdefg", "abcdefgh", "abcdefGHIjklmn"};
    switch (kind == 9 ? (int)rnd(7) : kind) {
    case 0: return v_null();
    case 1: return v_int((int64_t)rnd(20) - 10);
    case 2: return v_int(9007199254740992 + (int64_t)rnd(4));
    case 3: return v_real(rnd(3) ? 1 + rnd(5) * 2.220446049250313e-16 : rnd(4));
    case 4: {
        char *s = texts[rnd(64)];
        if (!*s) snprintf(s, sizeof texts[0], "%s%u%s", heads[rnd(6)], rnd(9) * rnd(1000), rnd(3) ? "" : &"        "[rnd(9)]);
        return rnd(20) ? v_text(s, (uint32_t)strlen(s)) : v_text("abcdefg\0", 7 + rnd(2));
    }
    case 5: {
        static char same[150] = "x"; /* (texts that are alike for long) */
        if (same[1] != 'y') memset(same + 1, 'y', sizeof same - 1);
        return v_text(same, 60 + rnd(90));
    }
    default: {
        Value v = {0};
        v.type = rnd(2) ? VT_BLOB : VT_VECTOR;
        if (v.type == VT_BLOB) return v_blob("\0\1\2\3\4\5\6\7\7\7", 5 + rnd(6));
        v.n = 2;
        v.u.v = vecs[rnd(4)];
        return v;
    }
    }
}

typedef struct Rows {
    Value v[3];
} Rows;

static const Value *vals(const void *ud, uint32_t at) { return ((const Rows *)ud)[at].v; }

static const KeySort *by;
static int cmp(const void *x, const void *y) {
    const KeyAt *a = x, *b = y;
    for (int j = 0; j < by->n; j++) {
        const Value u = vals(by->ud, a->at)[j], v = vals(by->ud, b->at)[j];
        const bool un = u.type == VT_NULL, vn = v.type == VT_NULL;
        if (un && vn) continue;
        if (un || vn) return un == by->nulls_last[j] ? 1 : -1;
        const int c = value_compare_coll(u, v, by->coll[j]);
        if (c) return by->desc[j] ? -c : c;
    }
    return (a->at > b->at) - (a->at < b->at);
}

/* As ORDER BY. */
static int ordered(int rounds) {
    int failures = 0;
    for (int round = 0; round < rounds; round++) {
        const size_t n = rnd(3) ? 2 + rnd(60) : 300 + rnd(3000);
        const int kinds[3] = {(int)rnd(10), (int)rnd(10), (int)rnd(10)};
        int coll[3];
        bool desc[3], last[3];
        for (int j = 0; j < 3; j++) coll[j] = (int)rnd(3), desc[j] = rnd(2), last[j] = rnd(2);
        Rows *r = malloc(sizeof *r * n);
        KeyAt *a = malloc(sizeof *a * n), *b = malloc(sizeof *b * n);
        for (size_t i = 0; i < n; i++) {
            for (int j = 0; j < 3; j++) r[i].v[j] = value(kinds[j]);
            a[i].at = b[i].at = (uint32_t)i;
        }
        const KeySort k = {.vals = vals, .ud = r, .n = 1 + (int)rnd(3), .coll = coll, .desc = desc, .nulls_last = last};
        by = &k;
        key_sort(&k, a, n, false);
        qsort(b, n, sizeof *b, cmp);
        for (size_t i = 0; i < n; i++) {
            if (a[i].at == b[i].at) continue;
            fprintf(stderr, "ordered round %d: %zu rows, kinds %d %d %d, %d keys: place %zu has row %u, not %u\n", round, n, kinds[0], kinds[1], kinds[2], k.n, i, a[i].at, b[i].at);
            failures++;
            break;
        }
        free(a);
        free(b);
        free(r);
    }
    return failures;
}

static int by_number(const void *a, const void *b) {
    const int64_t x = *(const int64_t *)a, y = *(const int64_t *)b;
    return (x > y) - (x < y);
}

/* ints_sort and u32_sort (util.h) against qsort. */
static int numbers(int rounds) {
    int failures = 0;
    for (int r = 0; r < rounds; r++) {
        const size_t n = rnd(3) ? rnd(300) : rnd(5000);
        const unsigned bits = 1 + rnd(64);
        const bool sorted = !rnd(8);
        int64_t *a = malloc(sizeof *a * (n + 1)), *b = malloc(sizeof *b * (n + 1));
        uint32_t *u = malloc(sizeof *u * (n + 1));
        for (size_t i = 0; i < n; i++) {
            const uint64_t x = (((uint64_t)rnd(1u << 30) << 34) ^ ((uint64_t)rnd(1u << 30) << 17) ^ rnd(1u << 30)) >> (64 - bits);
            a[i] = sorted ? (int64_t)(i / 2) : rnd(40) ? (int64_t)(x - (bits < 64 ? 1ull << (bits - 1) : 0)) : rnd(2) ? INT64_MIN : INT64_MAX;
            if (rnd(4) && bits < 60 && a[i] > INT64_MAX / 2) a[i] = 7;
        }
        memcpy(b, a, sizeof *a * n);
        for (size_t i = 0; i < n; i++) u[i] = (uint32_t)a[i];
        ints_sort(a, n);
        qsort(b, n, sizeof *b, by_number);
        bool ok = !memcmp(a, b, sizeof *a * n);
        for (size_t i = 0; i < n; i++) b[i] = u[i];
        u32_sort(u, n);
        qsort(b, n, sizeof *b, by_number);
        for (size_t i = 0; i < n; i++) ok = ok && u[i] == (uint32_t)b[i];
        if (!ok) fprintf(stderr, "round %d: %zu numbers of %u bits\n", r, n, bits);
        failures += !ok;
        free(a);
        free(b);
        free(u);
    }
    return failures;
}

int main(void) {
    int failures = ordered(400) + numbers(2000);
    for (int round = 0; round < 300; round++) {
        Table *t = table_new("t");
        for (int c = 0; c < 3; c++) table_add_column(t, c == 0 ? "a" : c == 1 ? "b" : "c", "");
        const size_t n = rnd(3) ? 2 + rnd(60) : 300 + rnd(3000);
        const bool by_pos = rnd(2);
        const int kinds[3] = {(int)rnd(10), (int)rnd(10), (int)rnd(10)};
        int cols[3] = {(int)rnd(3), 0, 0};
        cols[1] = (cols[0] + 1) % 3, cols[2] = (cols[0] + 2) % 3;
        const TableKey k = {.cols = cols, .n = 1 + (int)rnd(3)};
        for (size_t i = 0; i < n; i++) {
            const Value v[3] = {value(kinds[0]), value(kinds[1]), value(kinds[2])};
            const int64_t id = by_pos ? (int64_t)i * 3 - 50 : (int64_t)((i * 7919 + 13) % 100003) - 40000;
            vec_push(&t->rows, row_new(t, v, id));
        }
        SortItem *a = malloc(sizeof *a * n), *b = malloc(sizeof *b * n);
        bool ints = true;
        for (size_t i = 0; i < n; i++) b[i] = colidx_item(t, &k, i, &ints);
        memcpy(a, b, sizeof *a * n);
        colidx_sort(a, n, &k, ints, by_pos);
        colidx_sort_by(&k, ints, by_pos);
        qsort(b, n, sizeof *b, colidx_cmp);
        for (size_t i = 0; i < n; i++) {
            if (a[i].pos == b[i].pos && a[i].p == b[i].p && a[i].r == b[i].r) continue;
            fprintf(stderr, "round %d: %zu rows, kinds %d %d %d, %d columns: entry %zu is row %u, not %u\n", round, n, kinds[cols[0]], kinds[cols[1]], kinds[cols[2]], k.n, i, a[i].pos, b[i].pos);
            failures++;
            break;
        }
        free(a);
        free(b);
        table_free(t);
    }
    return failures != 0;
}
