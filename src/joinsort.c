/* Joins whose loops run in an order of their own (joinown.c), for a query
 * that shows the order of the rows (group_concat, a column that is one of
 * its group's rows): all rows are found first, sorted as SQLite's loops
 * would give them, by the rowids of its outermost table, then of the next,
 * and those that pass WHERE handed out one after the other. */
#include "exec_int.h"
#include "bigmem.h"
#include "keysort.h"

#include <string.h>

/* The rows found: n sources' rows each (NULL: a LEFT JOIN's row of NULLs). */
struct JoinSorted {
    const Row **row;
    size_t *alike; /* Scan.alike */
    size_t len, cap, next;
    uint32_t *at;  /* sorted */
};

static bool found(Scan *sc, struct JoinSorted *s, ScanStep step, bool *ok) {
    const size_t n = (size_t)sc->sl->n;
    Arena *a = sc->ctx->arena;
    while (step(sc, ok)) {
        const int pass = access_on_passes(sc, 0); /* (WHERE: what holds for a row already depends on how the loops found it) */
        if (pass < 0) return *ok = false;
        if (!pass) continue;
        if (s->len == s->cap) {
            const size_t cap = s->cap ? s->cap * 2 : 64;
            const Row **row = arena_alloc_raw(a, sizeof *row * cap * n);
            size_t *alike = arena_alloc_raw(a, sizeof *alike * cap);
            if (s->len) {
                memcpy(row, s->row, sizeof *row * s->len * n);
                memcpy(alike, s->alike, sizeof *alike * s->len);
            }
            s->row = row;
            s->alike = alike;
            s->cap = cap;
        }
        for (size_t k = 0; k < n; k++) s->row[s->len * n + k] = sc->now[k];
        s->alike[s->len++] = sc->alike;
    }
    return *ok;
}

typedef struct OneSource {
    const struct JoinSorted *s;
    size_t n, k;
} OneSource;

static const Value *source_vals(const void *ud, uint32_t at) {
    const OneSource *o = ud;
    return o->s->row[at * o->n + o->k]->vals;
}

/* From the last source SQLite goes through to the first: a stable sort by
 * each one's rowid, or by the columns of the index that finds its rows. */
static void sort(const Scan *sc, struct JoinSorted *s) {
    const size_t n = (size_t)sc->sl->n;
    Arena *a = sc->ctx->arena;
    KeyAt *key = mem_alloc(sizeof *key * (s->len + 1));
    s->at = arena_alloc_raw(a, sizeof *s->at * (s->len + 1));
    for (size_t i = 0; i < s->len; i++) s->at[i] = (uint32_t)i;
    for (size_t L = n; L-- > 0;) {
        const size_t k = (size_t)sc->sqlite_ord[L];
        bool sorted = true, all = true;
        for (size_t i = 0; i < s->len; i++) {
            const Row *r = s->row[s->at[i] * n + k];
            key[i] = (KeyAt){r ? (uint64_t)r->rowid ^ (uint64_t)1 << 63 : 0, s->at[i]};
            sorted = sorted && (!i || key[i - 1].p <= key[i].p);
            all = all && r;
        }
        const TableKey *by = sc->sqlite_keys[L];
        if (!sorted) key_sort_by_p(key, s->len);
        if (by && all) {
            const OneSource o = {s, n, k};
            int *coll = arena_alloc(a, sizeof *coll * (size_t)by->n);
            for (int i = 0; i < by->n; i++) coll[i] = key_coll(sc->sl->src[k].t, by, i);
            key_sort(&(KeySort){.vals = source_vals, .ud = &o, .col = by->cols, .n = by->n, .coll = coll, .desc = by->desc}, key, s->len, false);
        } else if (sorted) {
            continue;
        }
        for (size_t i = 0; i < s->len; i++) s->at[i] = key[i].at;
    }
    mem_free(key);
}

bool join_resorted(Scan *sc, ScanStep step, bool *ok) {
    struct JoinSorted *s = sc->sorted;
    const size_t n = (size_t)sc->sl->n;
    if (!s) {
        s = sc->sorted = arena_alloc(sc->ctx->arena, sizeof *s);
        sc->now = arena_alloc(sc->ctx->arena, sizeof *sc->now * n);
        if (!found(sc, s, step, ok)) return false;
        sort(sc, s);
    }
    *ok = true;
    if (s->next == s->len) return false;
    const size_t i = s->at[s->next], was = s->next ? s->at[s->next - 1] : i;
    for (size_t k = 0; k < n; k++) {
        const Row *r = s->row[i * n + k];
        if (!s->next || r != s->row[was * n + k]) scan_fill(sc, (int)k, r);
    }
    sc->alike = s->alike[i];
    s->next++;
    return true;
}
