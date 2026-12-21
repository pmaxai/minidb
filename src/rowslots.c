/* Rows by numbers that last: see rowslots.h. */
#include "rowslots.h"

#include <stdlib.h>
#include <string.h>

#include "bigmem.h"

void slots_free(RowSlots *s) {
    for (size_t i = 0; i < s->n; i++) {
        if (s->row[i]) row_unref(s->row[i]);
    }
    mem_free(s->row);
    vec_free(&s->dead);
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
}

uint32_t *slots_pack(RowSlots *s) {
    uint32_t *map = xmalloc(sizeof *map * (s->n + 1)), n = 0;
    for (size_t i = 0; i < s->n; i++) {
        map[i] = s->row[i] ? n : UINT32_MAX;
        if (s->row[i]) s->row[n++] = s->row[i];
    }
    s->n = n;
    vec_clear(&s->dead);
    return map;
}

/* ---- what changed ---- */

bool slots_diff(const RowSlots *s, const Table *t, size_t most, RowDiff *d) {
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

void rowdiff_free(RowDiff *d) {
    vec_free(&d->gone);
    vec_free(&d->changed);
    vec_free(&d->pos);
}

/* ---- slots and positions ---- */

/* How many dead slots are before slot x, or (by_live) before the x-th
 * live one; from: at least so many, walk: step on from there. */
static size_t dead_before(const RowSlots *s, uint32_t x, bool by_live, size_t from, bool walk) {
    const uint32_t *d = s->dead.items;
    size_t lo = from, hi = s->dead.len;
#define BEFORE(j) (by_live ? d[j] - (j) <= x : d[j] < x)
    if (walk) {
        while (lo < hi && BEFORE(lo)) lo++;
        return lo;
    }
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (BEFORE(mid)) lo = mid + 1;
        else hi = mid;
    }
#undef BEFORE
    return lo;
}

uint32_t slots_pos(const RowSlots *s, uint32_t slot) {
    return s->dead.len ? slot - (uint32_t)dead_before(s, slot, false, 0, false) : slot;
}

/* (n numbers in ascending order: from one to the next is a short walk if
 * they are many) */
static bool walks(const RowSlots *s, size_t n) { return n * 16 > s->dead.len; }

const uint32_t *slots_of_positions(const RowSlots *s, const uint32_t *pos, size_t n, Arena *a) {
    if (!s->dead.len) return pos;
    uint32_t *o = arena_alloc_raw(a, sizeof *o * (n + 1));
    const bool walk = walks(s, n);
    size_t d = 0;
    for (size_t i = 0; i < n; i++) {
        const bool on = i && pos[i] >= pos[i - 1];
        d = dead_before(s, pos[i], true, on ? d : 0, walk && on);
        o[i] = pos[i] + (uint32_t)d;
    }
    return o;
}

void slots_to_positions(const RowSlots *s, uint32_t *slots, size_t n) {
    if (!s->dead.len) return;
    const bool walk = walks(s, n);
    size_t d = 0;
    uint32_t last = 0;
    for (size_t i = 0; i < n; i++) {
        const uint32_t x = slots[i];
        const bool on = i && x >= last;
        d = dead_before(s, x, false, on ? d : 0, walk && on);
        last = x;
        slots[i] = x - (uint32_t)d;
    }
}
