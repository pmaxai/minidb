/* Keeping an inverted file up to date with its table (ivf.h ivf_sync):
 * rows that were deleted or changed leave their lists, new ones and new
 * versions go into their nearest. The entries are numbered by slots
 * (rowslots.h), so that nothing else moves. */
#include "ivf_int.h"

#include <stdlib.h>
#include <string.h>

#include "bigmem.h"
#include "util.h"

bool ivf_in_sync(const Ivf *ix, const Table *t) { return ix->version == t->version && ix->slots.live == t->rows.len; }

size_t ivf_rows(const Ivf *ix) { return ix->slots.live; }
size_t ivf_made_rows(const Ivf *ix) { return ix->made_rows; }

static void reserve(Ivf *ix, size_t n) {
    if (n <= ix->slots.cap) return;
    slots_reserve(&ix->slots, n);
    ix->ent = mem_realloc(ix->ent, sizeof *ix->ent * ix->slots.cap);
}

static void entry_put(Ivf *ix, size_t s, Row *r) {
    slots_put(&ix->slots, s, r);
    ix->ent[s] = (IvfEntry){r->rowid, r, UINT32_MAX, 0};
}

void ivf_entries(Ivf *ix, const Table *t) {
    const size_t n = t->rows.len;
    reserve(ix, n);
    for (size_t i = 0; i < n; i++) {
        if (i + 16 < n) __builtin_prefetch(t->rows.items[i + 16], 1);
        entry_put(ix, i, t->rows.items[i]);
    }
    ix->slots.n = ix->slots.live = n;
    ix->version = t->version;
}

void ivf_none_add(Ivf *ix, int col, uint32_t s) {
    const Value v = ix->ent[s].row->vals[col];
    vec_push(&ix->none, s);
    size_t i = ix->none.len - 1; /* (mostly the newest row) */
    for (; i > 0 && ix->none.items[i - 1] > s; i--) ix->none.items[i] = ix->none.items[i - 1];
    ix->none.items[i] = s;
    if (v.type == VT_NULL) return;
    bool zero = v.type == VT_VECTOR && v.n == ix->dims && !ix->l2;
    for (uint32_t d = 0; d < v.n && zero; d++) zero = v.u.v[d] == 0;
    ix->nzero++;
    if (!zero) ix->nodd++;
}

void ivf_none_drop(Ivf *ix, int col, uint32_t s) {
    size_t lo = 0, hi = ix->none.len;
    while (lo < hi) {
        const size_t mid = (lo + hi) / 2;
        if (ix->none.items[mid] < s) lo = mid + 1;
        else hi = mid;
    }
    if (lo == ix->none.len || ix->none.items[lo] != s) return;
    memmove(ix->none.items + lo, ix->none.items + lo + 1, sizeof(uint32_t) * (ix->none.len - lo - 1));
    ix->none.len--;
    const Value v = ix->ent[s].row->vals[col];
    if (v.type == VT_NULL) return;
    bool zero = v.type == VT_VECTOR && v.n == ix->dims && !ix->l2;
    for (uint32_t d = 0; d < v.n && zero; d++) zero = v.u.v[d] == 0;
    ix->nzero--;
    if (!zero) ix->nodd--;
}

uint32_t *ivf_none(const Ivf *ix, int col, bool zeros, Arena *a, size_t *n) {
    uint32_t *pos = arena_alloc_raw(a, sizeof *pos * (ix->none.len + 1));
    size_t o = 0;
    for (size_t i = 0; i < ix->none.len; i++) {
        const uint32_t s = ix->none.items[i];
        if (!zeros || ix->ent[s].row->vals[col].type != VT_NULL) pos[o++] = s;
    }
    slots_to_positions(&ix->slots, pos, o);
    *n = o;
    return pos;
}

uint32_t ivf_some_slot(const Ivf *ix, size_t i) {
    size_t lo = 0, hi = ix->none.len; /* how many of none come before it */
    while (lo < hi) {
        const size_t mid = (lo + hi) / 2;
        if (ix->none.items[mid] - mid <= i) lo = mid + 1;
        else hi = mid;
    }
    return (uint32_t)(i + lo);
}

void ivf_pack(Ivf *ix) {
    if (!ix->slots.dead.len) return;
    const size_t old = ix->slots.n;
    uint32_t *map = slots_pack(&ix->slots);
    for (size_t s = 0; s < old; s++) {
        if (map[s] != UINT32_MAX) ix->ent[map[s]] = ix->ent[s];
    }
    ivf_lists_keep(ix, map);
    for (size_t i = 0; i < ix->none.len; i++) ix->none.items[i] = map[ix->none.items[i]];
    free(map);
}

const uint32_t *ivf_positions(Ivf *ix) {
    if (!ix->slots.dead.len) return NULL;
    if (ix->cset) cache_build_lock(ix->cset);
    if (!ix->posof) {
        const RowSlots *s = &ix->slots;
        uint32_t *p = mem_alloc(sizeof *p * (s->n + 1)), gaps = 0;
        size_t i = 0;
        for (; gaps < s->dead.len; gaps++) {
            for (; i <= s->dead.items[gaps]; i++) p[i] = (uint32_t)i - gaps;
        }
        for (; i < s->n; i++) p[i] = (uint32_t)i - gaps;
        ix->posof = p;
    }
    if (ix->cset) cache_build_unlock(ix->cset);
    return ix->posof;
}

/* Entry s out of its list; it has another row soon, or none. */
static void leave(Ivf *ix, int col, uint32_t s) {
    if (ix->ent[s].list == UINT32_MAX) ivf_none_drop(ix, col, s);
    else ivf_list_drop(ix, s);
    ix->ent[s].list = UINT32_MAX;
    ix->ent[s].row = NULL;
    slots_drop(&ix->slots, s);
}

static void enter(Ivf *ix, const Table *t, int col, const uint32_t *todo, size_t n) {
    uint8_t *codes = ix->stride ? mem_alloc(n * (ix->stride + ix->stride2) + 1) : NULL;
    ivf_assign(ix, t, col, todo, n, codes);
    ivf_lists_add(ix, col, todo, n, codes);
    mem_free(codes);
}

/* The rows that differ, one by one. */
static bool update(Ivf *ix, const Table *t, int col) {
    RowDiff d = {0};
    const bool grown = table_grown_since(t, ix->version) && ix->slots.live <= t->rows.len;
    if (grown) d.from = ix->slots.live; /* (only rows appended since: no pass over the others) */
    bool ok = grown || slots_diff(&ix->slots, t, ix->slots.live / 8 + 64, &d);
    if (ok) {
        VEC(uint32_t) todo = {0};
        for (size_t i = 0; i < d.gone.len; i++) leave(ix, col, d.gone.items[i]);
        slots_bury(&ix->slots, d.gone.items, d.gone.len);
        for (size_t i = 0; i < d.changed.len; i++) {
            const uint32_t s = d.changed.items[i];
            leave(ix, col, s);
            entry_put(ix, s, t->rows.items[d.pos.items[i]]);
            vec_push(&todo, s);
        }
        const size_t more = t->rows.len - d.from;
        reserve(ix, ix->slots.n + more);
        for (size_t i = d.from; i < t->rows.len; i++) {
            entry_put(ix, ix->slots.n, t->rows.items[i]);
            vec_push(&todo, (uint32_t)ix->slots.n++);
        }
        ix->slots.live += more;
        enter(ix, t, col, todo.items, todo.len);
        vec_free(&todo);
        if (slots_sparse(&ix->slots)) ivf_pack(ix);
    }
    rowdiff_free(&d);
    return ok;
}

/* All entries anew; rows that are still there keep their lists. */
static void match_all(Ivf *ix, const Table *t, int col) {
    const size_t n = t->rows.len;
    bool ordered = true;
    for (size_t i = 1; i < n && ordered; i++) ordered = t->rows.items[i - 1]->rowid < t->rows.items[i]->rowid;
    RowSlots was = ix->slots;
    IvfEntry *old = ix->ent;
    ix->slots = (RowSlots){0};
    ix->ent = NULL;
    ivf_entries(ix, t);
    uint32_t *todo = xmalloc(sizeof(uint32_t) * (n + 1));
    /* old entry → its new number (UINT32_MAX: gone or changed) */
    uint32_t *map = xmalloc(sizeof(uint32_t) * (was.n + 1));
    for (size_t e = 0; e < was.n; e++) map[e] = UINT32_MAX;
    size_t ntodo = 0, j = 0;
    for (size_t i = 0; i < n; i++) {
        IvfEntry *e = &ix->ent[i];
        while (ordered && j < was.n && old[j].rowid < e->rowid) j++;
        if (ordered && j < was.n && old[j].row == e->row && old[j].list != UINT32_MAX) {
            e->list = old[j].list; /* unchanged row: stays */
            e->r = old[j].r;
            map[j] = (uint32_t)i;
        } else {
            todo[ntodo++] = (uint32_t)i;
        }
    }
    ivf_lists_keep(ix, map);
    free(map);
    slots_free(&was);
    mem_free(old);
    ix->none.len = ix->nzero = ix->nodd = 0;
    enter(ix, t, col, todo, ntodo);
    free(todo);
}

void ivf_sync(Ivf *ix, const Table *t, int col) {
    if (ivf_in_sync(ix, t)) return;
    mem_free(ix->posof);
    ix->posof = NULL;
    if (!update(ix, t, col)) match_all(ix, t, col);
    ix->version = t->version;
}
