/* Column indexes of a table that was just read from the file, from the data
 * stored there (colidx_file.h) instead of sorting all rows again. */
#include "colidx_file.h"
#include "colindex_int.h"

#include <stdlib.h>
#include <string.h>

#include "bigmem.h"
#include "catrec.h"
#include "exec_int.h"
#include "store.h"

/* The rows of the table by rowid: position + 1, 0: there is none. */
typedef struct {
    int64_t first;
    uint64_t span;
    bool dense;      /* rowid − first is the position */
    uint32_t *at;    /* else: … for each rowid from first on */
} Places;

static bool places_make(const Table *t, Places *p) {
    const size_t n = t->rows.len;
    *p = (Places){.first = t->rows.items[0]->rowid};
    p->span = (uint64_t)t->rows.items[n - 1]->rowid - (uint64_t)p->first + 1;
    p->dense = p->span == n;
    if (p->dense) return true;
    if (p->span > 16 * (uint64_t)n || !p->span) return false; /* (few rowids in use: sorted when wanted, as before) */
    p->at = mem_alloc(sizeof *p->at * (size_t)p->span);
    memset(p->at, 0, sizeof *p->at * (size_t)p->span);
    for (size_t i = 0; i < n; i++) {
        if (i + 16 < n) __builtin_prefetch(t->rows.items[i + 16]);
        p->at[t->rows.items[i]->rowid - p->first] = (uint32_t)i + 1;
    }
    return true;
}

static uint32_t place_of(const Places *p, int64_t rowid) {
    const uint64_t d = (uint64_t)rowid - (uint64_t)p->first;
    return d >= p->span ? 0 : p->dense ? (uint32_t)d + 1 : p->at[d];
}

typedef struct {
    int64_t *id;
    size_t n, cap;
} Ids;

static bool changed_row(void *ud, int64_t rowid, const uint8_t *data, uint32_t len) {
    (void)data, (void)len;
    Ids *c = ud;
    if (c->n == c->cap) c->id = xrealloc(c->id, sizeof *c->id * (c->cap = c->cap * 2 + 64));
    c->id[c->n++] = rowid;
    return true;
}

/* The arrays of index k of t: f's entries of the rows that did not change
 * since it was made, in its order, and the changed ones sorted between
 * them. NULL: something is wrong with them. */
static ColIndex *load(const Table *t, const TableKey *k, const ColIdxFile *f, const Places *at, const Ids *changed) {
    const size_t n = t->rows.len;
    const size_t cap = n + n / 8 + 64;
    ColIndex *ci = xcalloc(1, sizeof *ci);
    ci->pos = mem_alloc(sizeof *ci->pos * cap);
    ci->pfx = mem_alloc(sizeof *ci->pfx * cap);
    ci->refs = xmalloc(sizeof *ci->refs);
    *ci->refs = 1;
    bool *seen = xcalloc(n + 1, 1); /* (the row has its entry) */
    SortItem *add = mem_alloc(sizeof *add * (changed->n + 1));
    int64_t *ids = mem_alloc(sizeof *ids * (size_t)(f->n + 1));
    uint64_t *pfx = f->n <= n ? ci->pfx : mem_alloc(sizeof *pfx * (size_t)f->n);
    bool ints = f->flags & CF_INTS, ok = colidx_file_read(f, 0, (size_t)f->n, pfx, NULL, ids);
    size_t m = 0, o = 0;
    for (size_t i = 0; i < changed->n; i++) {
        const uint32_t p = place_of(at, changed->id[i]);
        if (!p || seen[p - 1]) continue;
        seen[p - 1] = true;
        add[m++] = colidx_item(t, k, p - 1, &ints);
    }
    for (size_t i = 0; i < f->n && ok; i++) {
        const uint32_t p = place_of(at, ids[i]);
        if (!p || seen[p - 1]) continue; /* (deleted, or changed) */
        seen[p - 1] = true;
        ci->pos[o] = p - 1;
        ci->pfx[o++] = pfx[i];
    }
    ok = ok && o + m == n; /* (every row once) */
    if (ok && m) {
        colidx_sort(add, m, k, ints, false);
        colidx_sort_by(k, ints, false);
        for (size_t to = n; m > 0;) { /* merged from the end */
            SortItem last = {0};
            if (o) last = (SortItem){t->rows.items[ci->pos[o - 1]], ci->pos[o - 1], ci->pfx[o - 1]};
            const bool mine = o && colidx_cmp(&last, &add[m - 1]) > 0;
            const SortItem x = mine ? last : add[m - 1];
            if (mine) o--;
            else m--;
            ci->pos[--to] = x.pos;
            ci->pfx[to] = x.p;
        }
    }
    if (pfx != ci->pfx) mem_free(pfx);
    mem_free(ids);
    mem_free(add);
    free(seen);
    ci->ints = ints;
    ci->cap = cap;
    ci->nrows = n;
    if (ok) return ci;
    colidx_data_release(ci);
    free(ci);
    return NULL;
}

void store_load_indexes(Db *db, Table *t) {
    if (!t->uid || t->rows.len < STORED_INDEX_ROWS || t->rows.len > UINT32_MAX || t->unsorted) return;
    Places at = {0};
    bool ready = false;
    const size_t nk = t->keys.len, all = nk + t->indexes.len;
    for (size_t i = 0; i < all; i++) {
        const TableKey *k = i < nk ? &t->keys.items[i] : &t->indexes.items[i - nk];
        const DirEntry *e = k->n && k->cols[0] >= 0 ? store_index(db, t, k->seq) : NULL;
        ColIdxFile f;
        if (!e || !colidx_file_open(&f, db->pager, e->root, (uint64_t)e->last_rowid, k->cols[0])) continue;
        if (f.n > t->rows.len + t->rows.len / 2) continue;
        if (!ready && !places_make(t, &at)) return;
        ready = true;
        Ids changed = {0};
        if (store_changed_rows(db, t, e->src_gen, t->rows.len / 8 + 64, changed_row, &changed)) {
            ColIndex *ci = load(t, k, &f, &at, &changed);
            if (ci) colidx_put(t, k, ci);
        }
        free(changed.id);
    }
    mem_free(at.at);
}
