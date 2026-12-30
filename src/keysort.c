/* Sorting rows by lists of values (keysort.h): 8 bytes at a time from the
 * left, by radix. Every step keeps the order of equal ones. */
#include "keysort.h"

#include <string.h>

#include "bigmem.h"
#include "colindex.h"

enum { FEW = 24, SOME = 200, BYTES = 7, DEEP = 9 * BYTES, AHEAD = 8, RUNS = 4 };

/* A text or blob of up to 7 bytes is all in its prefix (colidx_prefix). */
static bool all_in(uint64_t p) { return (p >> 62) == 1 && (p & 31) < 8; }

/* ---- by p ---- */

static void insertion(KeyAt *a, size_t n) {
    for (size_t i = 1; i < n; i++) {
        const KeyAt x = a[i];
        size_t j = i;
        for (; j && a[j - 1].p > x.p; j--) a[j] = a[j - 1];
        a[j] = x;
    }
}

/* Two sorted runs next to each other, a[0 … m) and a[m … n). */
static void join_runs(KeyAt *a, size_t m, size_t n, KeyAt *tmp) {
    if (a[m - 1].p <= a[m].p) return;
    memcpy(tmp, a, sizeof *a * m);
    for (size_t i = 0, j = m, o = 0; i < m; o++) {
        if (j < n && a[j].p < tmp[i].p) a[o] = a[j++];
        else a[o] = tmp[i++];
    }
}

static void merge(KeyAt *a, size_t n, KeyAt *tmp) {
    for (size_t i = 0; i < n; i += FEW) insertion(a + i, n - i < FEW ? n - i : FEW);
    for (size_t w = FEW; w < n; w *= 2) {
        for (size_t i = 0; i + w < n; i += 2 * w) join_runs(a + i, w, n - i < 2 * w ? n - i : 2 * w, tmp);
    }
}

/* Rows that are sorted, or a few times one after another (the cores of a
 * compound, each by an index), are joined. */
static bool by_runs(KeyAt *a, size_t n, KeyAt *tmp) {
    size_t from[RUNS], runs = 0;
    for (size_t i = 1; i < n; i++) {
        if (a[i - 1].p <= a[i].p) continue;
        if (runs == RUNS) return false;
        from[runs++] = i;
    }
    for (size_t r = 0; r < runs; r++) join_runs(a, from[r], r + 1 < runs ? from[r + 1] : n, tmp);
    return true;
}

/* A byte at a time from the right, those that differ. */
static void by_prefix(KeyAt *a, size_t n, KeyAt *tmp) {
    if (n <= SOME) {
        merge(a, n, tmp);
        return;
    }
    if (by_runs(a, n, tmp)) return;
    uint32_t count[8][256] = {{0}};
    for (size_t i = 0; i < n; i++) {
        for (int b = 0; b < 8; b++) count[b][a[i].p >> (8 * b) & 255]++;
    }
    KeyAt *from = a, *to = tmp;
    for (int b = 0; b < 8; b++) {
        if (count[b][a[0].p >> (8 * b) & 255] == n) continue;
        uint32_t at = 0;
        for (int v = 0; v < 256; v++) {
            const uint32_t c = count[b][v];
            count[b][v] = at;
            at += c;
        }
        for (size_t i = 0; i < n; i++) to[count[b][from[i].p >> (8 * b) & 255]++] = from[i];
        KeyAt *x = from;
        from = to;
        to = x;
    }
    if (from != a) memcpy(a, from, sizeof *a * n);
}

void key_sort_by_p(KeyAt *a, size_t n) {
    if (n < 2) return;
    KeyAt *tmp = mem_alloc(sizeof *tmp * n);
    by_prefix(a, n, tmp);
    mem_free(tmp);
}

/* ---- by values ---- */

typedef struct Sorter {
    const KeySort *k;
    KeyAt *tmp;
} Sorter;

static const Value *key_of(const KeySort *k, uint32_t at, int j) { return &k->vals(k->ud, at)[k->col ? k->col[j] : j]; }

/* The bytes of text v from byte off on, as collation coll compares them, in
 * out: at most 8. */
static uint32_t folded(Value v, uint32_t off, int coll, char *out) {
    uint32_t n = v.n;
    while (coll == COLL_RTRIM && n && v.u.s[n - 1] == ' ') n--;
    uint32_t m = 0;
    for (uint32_t i = off; i < n && m < 8; i++) {
        const char c = v.u.s[i];
        out[m++] = coll == COLL_NOCASE && c >= 'A' && c <= 'Z' ? (char)(c + 32) : c;
    }
    return m;
}

/* The prefix of v in column j, or (off) of what is behind its first off
 * bytes; as the column's order wants it. */
static uint64_t part(const KeySort *k, int j, Value v, uint32_t off) {
    const bool desc = k->desc && k->desc[j];
    if (v.type == VT_NULL && k->nulls_last) return k->nulls_last[j] ? UINT64_MAX : 0;
    char text[8];
    if (v.type == VT_TEXT && k->coll && k->coll[j]) {
        v.n = folded(v, off, k->coll[j], text);
        v.u.s = text;
    } else if (off) {
        v.u.s += off, v.n -= off;
    }
    const uint64_t p = colidx_prefix(v);
    return desc ? ~p : p;
}

static int compare(const KeySort *k, const KeyAt *a, const KeyAt *b, int j) {
    for (; j < k->n; j++) {
        const Value x = *key_of(k, a->at, j), y = *key_of(k, b->at, j);
        if (x.type == VT_NULL || y.type == VT_NULL) {
            if (x.type == y.type) continue;
            const bool last = k->nulls_last ? k->nulls_last[j] : k->desc && k->desc[j];
            return (x.type == VT_NULL) == last ? 1 : -1;
        }
        const int coll = k->coll ? k->coll[j] : 0, c = coll ? value_compare_coll(x, y, coll) : value_compare(x, y);
        if (c) return k->desc && k->desc[j] ? -c : c;
    }
    return 0;
}

static void by_compare(const Sorter *s, KeyAt *a, size_t n, KeyAt *tmp, int j) {
    if (n < 2) return;
    const size_t m = n / 2;
    by_compare(s, a, m, tmp, j);
    by_compare(s, a + m, n - m, tmp, j);
    if (compare(s->k, &a[m - 1], &a[m], j) <= 0) return;
    memcpy(tmp, a, sizeof *a * m);
    for (size_t i = 0, r = m, o = 0; i < m; o++) {
        if (r < n && compare(s->k, &a[r], &tmp[i], j) < 0) a[o] = a[r++];
        else a[o] = tmp[i++];
    }
}

/* Numbers whose prefixes are equal: are they all the same one? */
static bool all_same(const KeySort *k, const KeyAt *a, size_t n, int j) {
    const Value x = *key_of(k, a[0].at, j);
    for (size_t i = 1; i < n; i++) {
        const Value y = *key_of(k, a[i].at, j);
        if (y.type != x.type || y.u.i != x.u.i) return false;
    }
    return true;
}

static void sort_from(const Sorter *s, KeyAt *a, size_t n, int j, uint32_t off);

/* Sorts rows with the same p, made of column j from byte off on, by what
 * comes behind; their p is the same as before afterwards. */
static void sort_behind(const Sorter *s, KeyAt *a, size_t n, int j, uint32_t off) {
    const KeySort *k = s->k;
    const uint64_t was = a[0].p, p = k->desc && k->desc[j] ? ~was : was;
    const bool last = k->nulls_last ? k->nulls_last[j] : was != p;
    if (was == (last ? UINT64_MAX : 0)) { /* (NULLs) */
        j++;
        off = 0;
    } else if (p >> 62 == 1 && !all_in(p)) { /* (a longer text or blob) */
        off += BYTES;
        if (off > DEEP) {
            by_compare(s, a, n, s->tmp, j);
            return;
        }
    } else if (p >> 61 > 3 || (p >> 61 == 1 && (j || !k->ints) && !all_same(k, a, n, j))) { /* (vectors; numbers that are close) */
        by_compare(s, a, n, s->tmp, j);
        return;
    } else {
        j++;
        off = 0;
    }
    if (j == k->n) return;
    sort_from(s, a, n, j, off);
    for (size_t i = 0; i < n; i++) a[i].p = was;
}

/* Sorts rows by p, made of column j from byte off on, and what follows. */
static void sort_ready(const Sorter *s, KeyAt *a, size_t n, int j, uint32_t off) {
    by_prefix(a, n, s->tmp);
    for (size_t i = 0, m; i < n; i += m) {
        for (m = 1; i + m < n && a[i + m].p == a[i].p;) m++;
        if (m > 1) sort_behind(s, &a[i], m, j, off);
    }
}

/* Sorts rows that are equal in the columns before j and in the first off
 * bytes of that one. */
static void sort_from(const Sorter *s, KeyAt *a, size_t n, int j, uint32_t off) {
    for (size_t i = 0; i < n; i++) {
        if (i + AHEAD < n) __builtin_prefetch(key_of(s->k, a[i + AHEAD].at, j));
        a[i].p = part(s->k, j, *key_of(s->k, a[i].at, j), off);
    }
    sort_ready(s, a, n, j, off);
}

void key_sort(const KeySort *k, KeyAt *a, size_t n, bool ready) {
    if (!n || !k->n) return;
    KeyAt one[FEW], *tmp = n <= FEW ? one : mem_alloc(sizeof *tmp * n);
    const Sorter s = {k, tmp};
    if (ready) sort_ready(&s, a, n, 0, 0);
    else sort_from(&s, a, n, 0, 0);
    if (tmp != one) mem_free(tmp);
}
