/* Lookups in column indexes (colindex.h): the entries of a range of keys,
 * read from arrays that may be behind the table's rows (colindex_int.h). */
#include "colindex_int.h"

#include <stdlib.h>
#include <string.h>

/* The row of entry i; NULL if it was deleted or has another key now. */
static const Row *entry_row(const Table *t, const ColIndex *ci, size_t i, uint32_t *now) {
    const uint32_t p = ci->pos[i];
    if (colidx_in(ci->redo, ci->nredo, p)) return NULL;
    const size_t g = ci->ngone ? colidx_rank(ci->gone, ci->ngone, p) : 0;
    if (g < ci->ngone && ci->gone[g] == p) return NULL;
    *now = p - (uint32_t)g;
    return t->rows.items[*now];
}

/* A place in an index: values of its first n columns. */
typedef struct {
    const Value *v;
    int n;
    uint64_t p;  /* prefix of the first */
    int from;    /* columns whose equal prefixes decide (0 or 1) */
} Place;

static Place place_of(const ColIndex *ci, const Value *v, int n) {
    const uint64_t p = colidx_prefix(v[0]);
    return (Place){v, n, p, colidx_key_whole(ci, v[0], p) ? 1 : 0};
}

/* Column j of ci's entries as row r has it: the last one is the rowid. */
static inline Value col_of(const ColIndex *ci, const Row *r, int j) { return j < ci->nkey ? r->vals[ci->key[j]] : v_int(r->rowid); }

static int cmp_cols(const ColIndex *ci, const Row *r, const Value *v, int from, int n) {
    for (int j = from; j < n; j++) {
        const int c = value_compare(col_of(ci, r, j), v[j]);
        if (c) return c;
    }
    return 0;
}

/* How the rows of entry i and on compare with w, whose prefix they have.
 * Entries whose row is gone count as the next one with the same prefix (*i:
 * that one), past the last as greater. */
static int cmp_rows(const Table *t, const ColIndex *ci, size_t *i, const Place *w) {
    uint32_t now;
    for (size_t m = *i; m < ci->nrows && ci->pfx[m] == w->p; m++) {
        const Row *r = entry_row(t, ci, m, &now);
        if (!r) continue;
        *i = m;
        return cmp_cols(ci, r, w->v, w->from, w->n);
    }
    return 1;
}

/* How entry i compares with w. */
static inline int cmp_entry(const Table *t, const ColIndex *ci, size_t *i, const Place *w) {
    const uint64_t p = ci->pfx[*i];
    if (p != w->p) return p < w->p ? -1 : 1;
    return w->from == w->n ? 0 : cmp_rows(t, ci, i, w);
}

/* First entry of [lo, hi) that compares >= w (or > w when after). */
static size_t bound(const Table *t, const ColIndex *ci, size_t lo, size_t hi, const Place *w, bool after) {
    while (lo < hi) {
        const size_t mid = lo + (hi - lo) / 2;
        size_t m = mid;
        const int c = cmp_entry(t, ci, &m, w);
        if (c < 0 || (after && c == 0)) lo = m + 1;
        else hi = mid;
    }
    return lo;
}

/* The end of the entries equal to w that start at lo (or none do): steps
 * that double, then a binary search in the last one. */
static size_t run_end(const Table *t, const ColIndex *ci, size_t lo, const Place *w) {
    size_t step = 1, hi = lo;
    for (; hi < ci->nrows; hi += step, step *= 2) {
        size_t m = hi;
        if (cmp_entry(t, ci, &m, w) != 0) break;
        lo = m + 1;
        if (hi < m) hi = m;
    }
    return bound(t, ci, lo, hi < ci->nrows ? hi : ci->nrows, w, true);
}

/* Row r is one q asks ci for. */
static bool asked(const KeyProbe *q, const ColIndex *ci, const Row *r) {
    if (cmp_cols(ci, r, q->eq, 0, q->neq)) return false;
    if (q->lo) {
        const int c = value_compare(col_of(ci, r, q->neq), *q->lo);
        if (c < 0 || (c == 0 && q->lo_strict)) return false;
    }
    if (!q->hi) return true;
    const int c = value_compare(col_of(ci, r, q->neq), *q->hi);
    return c < 0 || (c == 0 && !q->hi_strict);
}

/* The rows q asks for that ci's arrays lack: *n positions; *last: they come
 * after all others in rowid order. */
static uint32_t *came_since(const Table *t, const ColIndex *ci, const KeyProbe *q, Arena *a, size_t *n, bool *last) {
    const Value *first = q->neq ? q->eq : q->lo, *end = q->neq ? q->eq : q->hi; /* (of the first column) */
    const uint64_t plo = first ? colidx_prefix(*first) : 0, phi = end ? colidx_prefix(*end) : UINT64_MAX;
    const size_t behind = colidx_behind(t, ci), old = colidx_old(ci);
    uint32_t *came = NULL;
    *n = 0;
    *last = true;
    for (size_t i = 0, g = 0; i < behind; i++) {
        size_t r = old + i - ci->nredo;
        if (i < ci->nredo) {
            while (g < ci->ngone && ci->gone[g] < ci->redo[i]) g++;
            if (g < ci->ngone && ci->gone[g] == ci->redo[i]) continue; /* (deleted later) */
            r = ci->redo[i] - g;
        }
        const uint64_t p = colidx_prefix(t->rows.items[r]->vals[ci->col]);
        if (p < plo || p > phi || !asked(q, ci, t->rows.items[r])) continue;
        if (!came) came = arena_alloc_raw(a, sizeof *came * behind);
        came[(*n)++] = (uint32_t)r;
        *last = *last && i >= ci->nredo;
    }
    return came;
}

static _Thread_local const Table *sort_rows; /* for cmp_pos (qsort has no context) */
static _Thread_local const ColIndex *sort_key;
static _Thread_local int sort_from;

/* Positions of rows equal in the key columns before sort_from, in index order. */
static int cmp_pos(const void *a, const void *b) {
    const Row *x = sort_rows->rows.items[*(const uint32_t *)a], *y = sort_rows->rows.items[*(const uint32_t *)b];
    for (int j = sort_from; j < sort_key->nkey; j++) {
        const int c = value_compare(x->vals[sort_key->key[j]], y->vals[sort_key->key[j]]);
        if (c) return c;
    }
    return (x->rowid > y->rowid) - (x->rowid < y->rowid);
}

/* The entries [from, to) of ci, which is behind, as they are now: without
 * the rows that left, with those that came. */
static void view(const Table *t, ColIndex *ci, size_t from, size_t to, const KeyProbe *q, Arena *a, const uint32_t **pos,
                 size_t *n) {
    size_t m, have = 0;
    bool last;
    uint32_t *came = came_since(t, ci, q, a, &m, &last);
    const bool as_is = !ci->ngone && !ci->nredo; /* (rows were only appended) */
    if (!m && as_is) {
        if (!rows_threaded) ci->used = colidx_statement();
        *pos = ci->pos + from;
        *n = to - from;
        return;
    }
    uint32_t *all = arena_alloc_raw(a, sizeof *all * (to - from + m + 1));
    if (as_is) {
        have = to - from;
        memcpy(all, ci->pos + from, sizeof *all * have);
    } else {
        for (size_t i = from; i < to; i++) have += entry_row(t, ci, i, &all[have]) != NULL;
    }
    colidx_looked_at(ci, to - from);
    *pos = all;
    *n = have + m;
    if (!m) return;
    if (last && q->neq == ci->nkey) {
        memcpy(all + have, came, sizeof *all * m);
        return;
    }
    sort_rows = t;
    sort_key = ci;
    sort_from = q->neq;
    qsort(came, m, sizeof *came, cmp_pos);
    for (size_t o = have + m; m > 0;) { /* merged from the end */
        if (have && cmp_pos(&all[have - 1], &came[m - 1]) > 0) all[--o] = all[--have];
        else all[--o] = came[--m];
    }
}

/* The entries of ci that q asks for: [*from, *to). */
static void entries(const Table *t, const ColIndex *ci, const KeyProbe *q, size_t *from, size_t *to) {
    *from = 0;
    *to = ci->nrows;
    if (!q->lo && !q->hi) {
        if (!q->neq) return;
        const Place w = place_of(ci, q->eq, q->neq);
        *from = bound(t, ci, 0, ci->nrows, &w, false);
        *to = run_end(t, ci, *from, &w);
        return;
    }
    Value tmp[8], *v = q->neq < 8 ? tmp : xmalloc(sizeof *v * (size_t)(q->neq + 1));
    if (q->neq) memcpy(v, q->eq, sizeof *v * (size_t)q->neq);
    for (int end = 0; end < 2; end++) {
        const Value *b = end ? q->hi : q->lo;
        if (b) v[q->neq] = *b;
        const int n = q->neq + (b != NULL);
        if (!n) continue;
        const Place w = place_of(ci, v, n);
        if (end) *to = bound(t, ci, *from, ci->nrows, &w, !b || !q->hi_strict);
        else *from = bound(t, ci, 0, ci->nrows, &w, b && q->lo_strict);
    }
    if (v != tmp) free(v);
}

bool colidx_find(Table *t, const TableKey *k, const KeyProbe *want, Arena *a, const uint32_t **pos, size_t *n) {
    KeyProbe above = *want, *q = &above;
    const bool all = !q->neq && !q->lo && !q->hi;
    if ((q->lo && q->lo->type == VT_NULL) || (q->hi && q->hi->type == VT_NULL)) {
        static const uint32_t none = 0;
        *pos = &none;
        *n = 0;
        return colidx_usable(t, k, true) != NULL;
    }
    const Value null = v_null();
    if (q->hi && !q->lo && q->neq < k->n) q->lo = &null, q->lo_strict = true;
    ColIndex *ci = colidx_usable(t, k, !all);
    if (!ci) return false;
    size_t from, to;
    entries(t, ci, q, &from, &to);
    if (!colidx_current(t, ci)) {
        if (to - from <= ci->nrows / 16) {
            view(t, ci, from, to, q, a, pos, n);
            return true;
        }
        ci = colidx_usable(t, k, false); /* (too many for a view: put right) */
        if (!ci) return false;
        entries(t, ci, q, &from, &to);
    }
    if (!rows_threaded) ci->used = colidx_statement();
    *pos = ci->pos + from;
    *n = to - from;
    return true;
}

bool colidx_equal(Table *t, int col, Value key, Arena *a, const uint32_t **pos, size_t *n) {
    return colidx_find(t, colidx_key_for(t, col), &(KeyProbe){.eq = &key, .neq = 1}, a, pos, n);
}

bool colidx_range(Table *t, int col, const Value *lo, bool lo_strict, const Value *hi, bool hi_strict, Arena *a,
                  const uint32_t **pos, size_t *n) {
    return colidx_find(t, colidx_key_for(t, col), &(KeyProbe){.lo = lo, .hi = hi, .lo_strict = lo_strict, .hi_strict = hi_strict}, a,
                       pos, n);
}

size_t colidx_first_keys(const Table *t, int col, bool back, size_t keys, size_t most) {
    const TableKey *key = colidx_key_for(t, col);
    const ColIndex *ci = key ? colidx_built(t, key) : NULL;
    if (!ci || keys > 4096) return SIZE_MAX;
    size_t i = 0; /* entries gone past, all of whole keys */
    for (size_t k = 0; k < keys; k++) {
        if (i >= ci->nrows || i > most) return SIZE_MAX;
        const Value v = t->rows.items[ci->pos[back ? ci->nrows - 1 - i : i]]->vals[ci->col];
        const Place w = place_of(ci, &v, 1);
        i = back ? ci->nrows - bound(t, ci, 0, ci->nrows, &w, false) : bound(t, ci, 0, ci->nrows, &w, true);
    }
    return i <= most ? i : SIZE_MAX;
}
