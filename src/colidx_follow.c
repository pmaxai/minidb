/* Column indexes that follow their table's changes (colindex_int.h): what
 * DELETE and UPDATE note, and the pass that puts it into the arrays.
 *
 * Sorting a million rows takes half a second; moving the entries between
 * the few that change costs a memmove, so an index stays usable through
 * any mix of single-row changes and lookups. */
#include "colindex_int.h"

#include <stdlib.h>
#include <string.h>

#include "bigmem.h"
#include "util.h"
#include "xvals.h"

size_t colidx_rank(const uint32_t *a, size_t n, uint32_t p) {
    size_t lo = 0, hi = n;
    while (lo < hi) {
        const size_t mid = lo + (hi - lo) / 2;
        if (a[mid] < p) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

/* As many changes are worth noting; with more the index is built again. */
static size_t most_notes(const ColIndex *ci) { return 1024 + ci->nrows / 256; }

/* Row numbers of now (ascending, all below colidx_old) into those of ci's
 * entries. */
static void old_numbers(const ColIndex *ci, uint32_t *p, size_t n) {
    for (size_t i = 0, k = 0; i < n; i++) {
        while (k < ci->ngone && ci->gone[k] <= p[i] + k) k++;
        p[i] += (uint32_t)k;
    }
}

/* The ascending lists *a and b as one, each number once. */
static void add_notes(uint32_t **a, size_t *na, const uint32_t *b, size_t nb) {
    uint32_t *all = xmalloc(sizeof *all * (*na + nb + 1));
    size_t i = 0, j = 0, n = 0;
    while (i < *na || j < nb) {
        const uint32_t x = j == nb || (i < *na && (*a)[i] <= b[j]) ? (*a)[i++] : b[j++];
        if (!n || all[n - 1] != x) all[n++] = x;
    }
    free(*a);
    *a = all;
    *na = n;
}

void colidx_deleted(Table *t, uint64_t v_start, size_t old_len, const size_t *pos, size_t n) {
    uint32_t *p = NULL;
    for (ColIndex *ci = t->colidx; ci; ci = ci->next) {
        if (!ci->pos || ci->version != v_start || colidx_old(ci) > old_len) continue;
        size_t m = 0; /* those it has entries for (the others were appended since) */
        while (m < n && pos[m] < colidx_old(ci)) m++;
        if (ci->ngone + m > most_notes(ci)) continue;
        if (!p) p = xmalloc(sizeof *p * (n + 1));
        for (size_t i = 0; i < m; i++) p[i] = (uint32_t)pos[i];
        old_numbers(ci, p, m);
        add_notes(&ci->gone, &ci->ngone, p, m);
        ci->version = t->version;
    }
    free(p);
    if (t->xvals) xvals_deleted(t, v_start, old_len, pos, n);
}

void colidx_carry(Table *t, uint64_t v0) {
    for (ColIndex *ci = t->colidx; ci; ci = ci->next) {
        if (ci->version == v0) ci->version = t->version;
    }
    if (t->xvals) xvals_carry(t, v0);
}

static int cmp_u32(const void *a, const void *b) {
    const uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return (x > y) - (x < y);
}

void colidx_changed(Table *t, uint64_t v_start, const bool *cols, const size_t *pos, Row *const *fresh, size_t n) {
    uint32_t *p = NULL;
    for (ColIndex *ci = t->colidx; ci; ci = ci->next) {
        if (!ci->pos || ci->version != v_start) continue;
        bool keys = !cols;
        for (int i = 0; i < ci->nkey && cols; i++) keys |= cols[ci->key[i]];
        if (!keys) {
            ci->version = t->version;
            continue;
        }
        if (ci->nredo + n > most_notes(ci)) continue;
        if (!p) p = xmalloc(sizeof *p * (n + 1));
        size_t m = 0;
        for (size_t i = 0; i < n; i++) {
            if (fresh[i] && pos[i] < colidx_old(ci)) p[m++] = (uint32_t)pos[i];
        }
        qsort(p, m, sizeof *p, cmp_u32);
        old_numbers(ci, p, m);
        add_notes(&ci->redo, &ci->nredo, p, m);
        ci->version = t->version;
    }
    free(p);
    if (t->xvals) xvals_changed(t, v_start, cols, pos, fresh, n);
}

/* ---- putting the notes into the arrays ---- */

enum { BLOCK = 1024, FEW = 12 };

/* The entries src has without the rows gone and redo, numbered without the
 * gone ones; into pos and pfx, which may be src's own arrays. */
static size_t drop_entries(const ColIndex *src, uint32_t *pos, uint64_t *pfx) {
    const uint32_t *gone = src->gone, *redo = src->redo;
    const size_t ngone = src->ngone, nredo = src->nredo, n = src->nrows;
    uint32_t *to = NULL; /* many: old number → new one (UINT32_MAX: none) */
    if (ngone + nredo > FEW) {
        to = xmalloc(sizeof *to * (n + 1));
        size_t k = 0;
        for (size_t p = 0; p < n; p++) {
            const bool is = k < ngone && gone[k] == p;
            to[p] = is ? UINT32_MAX : (uint32_t)(p - k);
            k += is;
        }
        for (size_t i = 0; i < nredo; i++) to[redo[i]] = UINT32_MAX;
    }
    size_t o = 0;
    for (size_t i = 0; i < n; i += BLOCK) {
        uint32_t shift[BLOCK] = {0}, out[BLOCK], hit = 0; /* (the loops of BLOCK rounds become vector code) */
        const uint32_t *p = src->pos + i;
        const size_t m = n - i < BLOCK ? n - i : BLOCK;
        if (!to && m == BLOCK) {
            for (size_t g = 0; g < ngone; g++) {
                const uint32_t d = gone[g];
                for (size_t j = 0; j < BLOCK; j++) shift[j] += p[j] > d;
                for (size_t j = 0; j < BLOCK; j++) hit |= p[j] == d;
            }
            for (size_t g = 0; g < nredo; g++) {
                const uint32_t d = redo[g];
                for (size_t j = 0; j < BLOCK; j++) hit |= p[j] == d;
            }
            if (!hit) {
                for (size_t j = 0; j < BLOCK; j++) out[j] = p[j] - shift[j];
                memcpy(pos + o, out, sizeof out);
                if (pfx + o != src->pfx + i) memmove(pfx + o, src->pfx + i, sizeof *pfx * BLOCK);
                o += BLOCK;
                continue;
            }
        }
        for (size_t j = 0; j < m; j++) {
            const uint32_t x = p[j];
            uint32_t y;
            if (to) y = to[x];
            else if (colidx_in(redo, nredo, x) || colidx_in(gone, ngone, x)) y = UINT32_MAX;
            else y = x - (uint32_t)colidx_rank(gone, ngone, x);
            if (y == UINT32_MAX) continue;
            pfx[o] = src->pfx[i + j];
            pos[o++] = y;
        }
    }
    free(to);
    return o;
}

/* The rows ci's arrays lack, sorted. */
static SortItem *missing(const Table *t, const TableKey *k, const ColIndex *ci, size_t *n, bool *ints) {
    SortItem *it = mem_alloc(sizeof *it * (colidx_behind(t, ci) + 1));
    size_t m = 0;
    for (size_t i = 0, g = 0; i < ci->nredo; i++) {
        while (g < ci->ngone && ci->gone[g] < ci->redo[i]) g++;
        if (g < ci->ngone && ci->gone[g] == ci->redo[i]) continue;
        it[m++] = colidx_item(t, k, ci->redo[i] - g, ints);
    }
    for (size_t r = colidx_old(ci); r < t->rows.len; r++) it[m++] = colidx_item(t, k, r, ints);
    colidx_sort(it, m, k, *ints, false);
    *n = m;
    return it;
}

/* Where x goes among the first n entries. */
static size_t place(const Table *t, const uint32_t *pos, const uint64_t *pfx, size_t n, const SortItem *x) {
    size_t lo = 0, hi = n;
    while (lo < hi) {
        const size_t mid = lo + (hi - lo) / 2;
        bool before = pfx[mid] < x->p;
        if (pfx[mid] == x->p) {
            const SortItem e = {t->rows.items[pos[mid]], pos[mid], pfx[mid]};
            before = colidx_cmp(&e, x) < 0;
        }
        if (before) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

void colidx_refresh(const Table *t, const TableKey *k, const ColIndex *from, ColIndex *to) {
    size_t m;
    bool ints = from->ints;
    SortItem *add = missing(t, k, from, &m, &ints);
    const size_t n = t->rows.len;
    uint32_t *pos = from->pos;
    uint64_t *pfx = from->pfx;
    size_t cap = from->cap;
    const bool in_place = to == from && n <= cap && from->used != colidx_statement() && __atomic_load_n(from->refs, __ATOMIC_ACQUIRE) == 1;
    if (!in_place) {
        cap = n + n / 8 + 64;
        pos = mem_alloc(sizeof *pos * cap);
        pfx = mem_alloc(sizeof *pfx * cap);
    }
    const uint32_t *old = from->pos;
    const uint64_t *oldp = from->pfx;
    size_t end = from->nrows;
    if (from->ngone || from->nredo) {
        end = drop_entries(from, pos, pfx);
        old = pos;
        oldp = pfx;
    }
    colidx_sort_by(k, ints, false);
    for (size_t i = m; i-- > 0;) { /* from the end: the entries before `end` are not moved yet */
        const size_t at = place(t, old, oldp, end, &add[i]);
        memmove(pos + at + i + 1, old + at, sizeof *pos * (end - at));
        memmove(pfx + at + i + 1, oldp + at, sizeof *pfx * (end - at));
        pos[at + i] = add[i].pos;
        pfx[at + i] = add[i].p;
        end = at;
    }
    if (old != pos) {
        memcpy(pos, old, sizeof *pos * end);
        memcpy(pfx, oldp, sizeof *pfx * end);
    }
    mem_free(add);
    if (!in_place) {
        if (to == from) colidx_data_keep(to);
        to->pos = pos;
        to->pfx = pfx;
        to->cap = cap;
        to->refs = xmalloc(sizeof *to->refs);
        *to->refs = 1;
        to->used = 0;
    }
    to->ints = ints;
    to->nrows = n;
    to->looked = 0;
    free(to->gone);
    free(to->redo);
    to->gone = to->redo = NULL;
    to->ngone = to->nredo = 0;
    __atomic_store_n(&to->version, t->version, __ATOMIC_RELEASE);
}
