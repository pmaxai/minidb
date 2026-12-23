/* Rows by numbers that last: see rowslots.h. */
#include "rowslots.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bigmem.h"

void slots_free(RowSlots *s) {
    for (size_t i = 0; i < s->n; i++) {
        if (s->row[i]) row_unref(s->row[i]);
    }
    mem_free(s->row);
    vec_free(&s->dead);
    free(s->first);
    *s = (RowSlots){0};
}

void slots_reserve(RowSlots *s, size_t n) {
    if (n <= s->cap) return;
    s->cap = s->cap ? n + n / 4 + 16 : n + 1;
    s->row = mem_realloc(s->row, sizeof *s->row * s->cap);
}

void slots_bury(RowSlots *s, const uint32_t *gone, size_t n) {
    size_t x = s->dead.len, y = n;
    vec_reserve(&s->dead, x + y);
    uint32_t *d = s->dead.items;
    s->dead.len = x + y;
    for (size_t o = x + y; y > 0; o--) { /* merged from the end */
        if (x && d[x - 1] > gone[y - 1]) d[o - 1] = d[x - 1], x--;
        else d[o - 1] = gone[y - 1], y--;
    }
    s->live -= n;
    if (!s->dead.len) return;
    s->nfirst = (d[s->dead.len - 1] >> 8) + 1;
    s->first = xrealloc(s->first, sizeof *s->first * s->nfirst);
    for (size_t b = 0, k = 0; b < s->nfirst; b++) {
        while (d[k] >> 8 < b) k++;
        s->first[b] = (uint32_t)k;
    }
}

uint32_t *slots_pack(RowSlots *s) {
    uint32_t *map = xmalloc(sizeof *map * (s->n + 1)), n = 0;
    for (size_t i = 0; i < s->n; i++) {
        map[i] = s->row[i] ? n : UINT32_MAX;
        if (s->row[i]) s->row[n++] = s->row[i];
    }
    s->n = n;
    vec_clear(&s->dead);
    s->nfirst = 0;
    return map;
}

/* ---- slots and positions ---- */

/* How many dead slots are before the x-th live one (at least from). */
static size_t dead_to(const RowSlots *s, uint32_t x, size_t from) {
    const uint32_t *d = s->dead.items;
    size_t lo = x >> 8 < s->nfirst ? s->first[x >> 8] : s->dead.len, hi = s->dead.len;
    if (lo < from) lo = from;
#define BEFORE(j) (d[j] - (j) <= x)
    for (int step = 0; step < 8; step++, lo++) {
        if (lo >= hi || !BEFORE(lo)) return lo;
    }
    while (lo < hi) {
        const size_t mid = (lo + hi) / 2;
        if (BEFORE(mid)) lo = mid + 1;
        else hi = mid;
    }
#undef BEFORE
    return lo;
}

uint32_t slots_dead_to(const RowSlots *s, uint32_t pos) { return (uint32_t)dead_to(s, pos, 0); }

void slots_from_positions(const RowSlots *s, const uint32_t *pos, size_t n, uint32_t *o) {
    size_t d = 0;
    for (size_t i = 0; i < n; i++) {
        d = dead_to(s, pos[i], i && pos[i] >= pos[i - 1] ? d : 0);
        o[i] = pos[i] + (uint32_t)d;
    }
}

const uint32_t *slots_of_positions(const RowSlots *s, const uint32_t *pos, size_t n, Arena *a) {
    if (!s->dead.len) return pos;
    uint32_t *o = arena_alloc_raw(a, sizeof *o * (n + 1));
    slots_from_positions(s, pos, n, o);
    return o;
}

void slots_to_positions(const RowSlots *s, uint32_t *slots, size_t n) {
    if (!s->dead.len) return;
    for (size_t i = 0; i < n; i++) slots[i] = slots_pos(s, slots[i]);
}

/* ---- what changed ---- */

void rowdiff_free(RowDiff *d) {
    vec_free(&d->gone);
    vec_free(&d->changed);
    vec_free(&d->pos);
}

static bool diff_all(const RowSlots *s, const Table *t, size_t most, RowDiff *d) {
    enum { RUN = 512 };
    Row *const *now = t->rows.items;
    const size_t n = t->rows.len;
    size_t i = 0, x = 0, k = 0; /* the next row of the table, slot, entry of dead */
    while (x < s->n) {
        const size_t end = k < s->dead.len ? s->dead.items[k] : s->n; /* (live up to here) */
        while (x < end) {
            size_t m = end - x < n - i ? end - x : n - i;
            if (m > RUN) m = RUN;
            if (m && memcmp(s->row + x, now + i, sizeof *now * m) == 0) {
                x += m, i += m;
                continue;
            }
            while (m && s->row[x] == now[i]) x++, i++, m--;
            if (i < n && s->row[x]->rowid > now[i]->rowid) return false;
            if (d->gone.len + d->changed.len >= most) return false;
            if (i < n && s->row[x]->rowid == now[i]->rowid) {
                vec_push(&d->changed, (uint32_t)x);
                vec_push(&d->pos, (uint32_t)i);
                i++;
            } else {
                vec_push(&d->gone, (uint32_t)x);
            }
            x++;
        }
        x = end + 1, k++; /* (past the dead one) */
    }
    d->from = i;
    return true;
}

/* The row in s's x-th live slot, which is x + *k (*k: no more than that
 * when called). */
static const Row *live_row(const RowSlots *s, size_t x, size_t *k) {
    *k = dead_to(s, (uint32_t)x, *k);
    return s->row[x + *k];
}

/* The noted rows are looked up in the table. All rows before one of them
 * that are not noted are in s, too (rows appended since come last), so
 * where it was in s follows from how many before it are gone. */
bool slots_diff_noted(const RowSlots *s, const Table *t, uint64_t v, RowDiff *d) {
    int64_t id[NOTES_MOST];
    size_t m, lo = 0;
    if (!notes_since(t, v, id, &m)) return false;
    Row *const *now = t->rows.items;
    const size_t n = t->rows.len;
    for (size_t i = 0; i < m; i++) {
        for (size_t hi = n; lo < hi;) {
            const size_t mid = lo + (hi - lo) / 2;
            if (now[mid]->rowid < id[i]) lo = mid + 1;
            else hi = mid;
        }
        const bool here = lo < n && now[lo]->rowid == id[i];
        size_t x = lo + d->gone.len, k = 0;
        if (x > s->live) x = s->live;
        const Row *before = x ? live_row(s, x - 1, &k) : NULL, *at = x < s->live ? live_row(s, x, &k) : NULL;
        /* (not so: a new row came before one that was there) */
        if (x && (!before || before->rowid >= id[i])) return false;
        if (x < s->live && (!at || at->rowid < id[i])) return false;
        const bool was = at && at->rowid == id[i];
        if (was && !here) {
            vec_push(&d->gone, (uint32_t)(x + k));
        } else if (was && at != now[lo]) {
            vec_push(&d->changed, (uint32_t)(x + k));
            vec_push(&d->pos, (uint32_t)lo);
        } else if (!was && here && x < s->live) {
            return false;
        }
    }
    d->from = s->live - d->gone.len;
    return d->from <= n;
}

#ifdef __SANITIZE_ADDRESS__
/* The checking build compares what the notes say with the rows. */
static void check_noted(const RowSlots *s, const Table *t, const RowDiff *d) {
    RowDiff e = {0};
    const bool same = diff_all(s, t, SIZE_MAX, &e) && e.from == d->from && e.gone.len == d->gone.len && e.changed.len == d->changed.len &&
                      (!e.gone.len || memcmp(e.gone.items, d->gone.items, sizeof *e.gone.items * e.gone.len) == 0) &&
                      (!e.changed.len || (memcmp(e.changed.items, d->changed.items, sizeof *e.changed.items * e.changed.len) == 0 &&
                                          memcmp(e.pos.items, d->pos.items, sizeof *e.pos.items * e.pos.len) == 0));
    if (!same) {
        fprintf(stderr, "rownotes: %s: %zu rows gone, %zu changed, new from %zu; by comparing them %zu, %zu, %zu\n", t->name,
                d->gone.len, d->changed.len, d->from, e.gone.len, e.changed.len, e.from);
        abort();
    }
    rowdiff_free(&e);
}
#endif

bool slots_diff(const RowSlots *s, const Table *t, uint64_t v, size_t most, RowDiff *d) {
    if (slots_diff_noted(s, t, v, d)) {
#ifdef __SANITIZE_ADDRESS__
        check_noted(s, t, d);
#endif
        return d->gone.len + d->changed.len <= most;
    }
    d->gone.len = d->changed.len = d->pos.len = 0;
    return diff_all(s, t, most, d);
}
