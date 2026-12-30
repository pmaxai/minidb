#include "cold_cover.h"

#include "bigmem.h"
#include "btree.h"
#include "catrec.h"
#include "codec.h"
#include "cold_int.h"
#include "colindex.h"
#include "colindex_int.h"
#include "store.h"

#include <string.h>

typedef struct Entries {
    int64_t *id;
    uint64_t *p[2];
    size_t n;
} Entries;

struct ColdCover {
    const Table *t;
    int col[2], aff[2]; /* -1: none */
    bool sorted;        /* the entries are in the index's order (else it is followed by the rows changed since) */
    int once;           /* a value comes once (Entries.id: none; 2: how many rows it stands for) */
    char name[64];
    Entries e;
};

static void entries_make(Entries *e, size_t n, bool two) {
    e->id = mem_alloc(sizeof *e->id * (n + 1));
    e->p[0] = mem_alloc(sizeof *e->p[0] * (n + 1));
    e->p[1] = two ? mem_alloc(sizeof *e->p[1] * (n + 1)) : NULL;
    e->n = 0;
}

static void entries_free(Entries *e) {
    mem_free(e->id);
    mem_free(e->p[0]);
    mem_free(e->p[1]);
    *e = (Entries){0};
}

void cold_cover_free(ColdCover *c) {
    if (!c) return;
    entries_free(&c->e);
    free(c);
}

/* ---- what changed since ---- */

/* Rowids after lo up to hi: rows as they were. */
typedef struct Span {
    int64_t lo, hi;
} Span;

typedef struct Merge {
    ColdCover *c;
    VEC(Span) same;
    uint64_t rows;  /* … so many */
    int64_t last;   /* the last rowid told */
    bool begun;
    size_t most;
    Arena a;
    bool ok;
} Merge;

static bool kept(void *ud, uint64_t rows, int64_t max) {
    Merge *m = ud;
    if (m->same.len && m->same.items[m->same.len - 1].hi == m->last && m->begun) {
        m->same.items[m->same.len - 1].hi = max;
    } else {
        vec_push(&m->same, ((Span){m->begun ? m->last : INT64_MIN, max}));
    }
    m->rows += rows;
    m->last = max;
    m->begun = true;
    return true;
}

static bool changed(void *ud, int64_t rowid, const uint8_t *data, uint32_t len) {
    Merge *m = ud;
    ColdCover *c = m->c;
    Dec d = {data, data + len, true};
    Value v[2] = {v_null(), v_null()};
    const int last = c->col[0] > c->col[1] ? c->col[0] : c->col[1];
    for (int i = 0; i <= last; i++) {
        if (i == c->col[0] || i == c->col[1]) v[i == c->col[1]] = stored_value(&d, &m->a, &c->t->cols[i]);
        else if (d.p < d.end) dec_skip(&d);
    }
    m->ok = d.ok && c->e.n < m->most;
    for (int k = 0; k < 2 && m->ok; k++) {
        if (!c->e.p[k]) continue;
        m->ok = colidx_value_whole(v[k]) && v[k].type != VT_BLOB;
        c->e.p[k][c->e.n] = colidx_prefix(v[k]);
    }
    if (m->ok) c->e.id[c->e.n++] = rowid;
    m->last = rowid;
    m->begun = true;
    arena_reset(&m->a);
    return m->ok;
}

/* The entries of rows that are as they were stay, and the changed rows
 * follow them (c->e so far). False: some rows were deleted, and which is
 * not known. */
static bool merge(Merge *m, Entries *was) {
    Entries *more = &m->c->e;
    size_t o = 0;
    for (size_t i = 0; i < was->n; i++) {
        size_t lo = 0, hi = m->same.len;
        while (lo < hi) {
            const size_t mid = (lo + hi) / 2;
            if (m->same.items[mid].hi < was->id[i]) lo = mid + 1;
            else hi = mid;
        }
        if (lo == m->same.len || was->id[i] <= m->same.items[lo].lo) continue;
        was->id[o] = was->id[i];
        for (int k = 0; k < 2; k++) {
            if (was->p[k]) was->p[k][o] = was->p[k][i];
        }
        o++;
    }
    if (o != m->rows) return false;
    Entries all = {mem_realloc(was->id, sizeof *was->id * (o + more->n + 1)), {NULL, NULL}, o + more->n};
    memcpy(all.id + o, more->id, sizeof *all.id * more->n);
    for (int k = 0; k < 2; k++) {
        if (!was->p[k]) continue;
        all.p[k] = mem_realloc(was->p[k], sizeof *was->p[k] * (o + more->n + 1));
        memcpy(all.p[k] + o, more->p[k], sizeof *all.p[k] * more->n);
    }
    *was = (Entries){0};
    entries_free(more);
    *more = all;
    return true;
}

/* ---- */

bool cold_prefixes_readable(const uint64_t *p, size_t n, int aff, bool ints) {
    uint64_t bad = 0, number = 0;
    for (size_t i = 0; i < n; i++) {
        const uint64_t kind = p[i] >> 61;
        number |= kind == 1;
        bad |= kind > 2 || (kind == 2 && (p[i] & 31) > 7);
    }
    return !bad && (!number || (ints && (aff == AFF_INTEGER || aff == AFF_NUMERIC || aff == AFF_REAL)));
}

/* One entry per value of the first column (their rowids are nobody's); false: not to be had. */
static bool fill_once(ColdCover *c, const ColdIndex *ci) {
    enum { BATCH = 1024, FEW = 4 };
    const uint64_t n = ci->f.n;
    const bool count = c->once == 2;
    uint64_t p[BATCH], last = 0;
    size_t cap = 0;
    bool ok = true;
    for (uint64_t at = 0; at < n && ok;) {
        const size_t m = n - at < BATCH ? (size_t)(n - at) : BATCH, was = c->e.n;
        if (c->e.n + m > cap) {
            cap = cap ? 2 * cap : 4 * BATCH;
            c->e.p[0] = mem_realloc(c->e.p[0], sizeof *p * cap);
            if (count) c->e.id = mem_realloc(c->e.id, sizeof *c->e.id * (cap + 1));
        }
        ok = colidx_file_read(&ci->f, at, m, p, NULL, NULL);
        for (size_t i = 0; i < m && ok; i++) {
            const bool new = p[i] != last || !(at + i);
            c->e.p[0][c->e.n] = p[i];
            if (count && new) c->e.id[c->e.n] = (int64_t)(at + i); /* (its first entry) */
            c->e.n += new;
            last = p[i];
        }
        at += m;
        if (ok && at < n && c->e.n - was < FEW) ok = colidx_file_rank(&ci->f, last, true, at, &at); /* (on to the next value) */
    }
    ok = ok && cold_prefixes_readable(c->e.p[0], c->e.n, c->aff[0], ci->f.flags & CF_INTS);
    if (!ok) entries_free(&c->e);
    if (ok && count) c->e.id[c->e.n] = (int64_t)n;
    c->sorted = ok;
    return ok;
}

/* The entries of an index as it is in the file, up to date; false: not to
 * be had. */
static bool fill(Db *db, ColdCover *c, const Table *t, ColdIndex *ci, bool two, bool second) {
    const size_t n = (size_t)ci->f.n;
    if (c->once && n && !two && !second && ci->made >= t->root_gen && n == t->root_rows) return fill_once(c, ci);
    if (c->once == 2) return false; /* (the rows are to be counted) */
    c->once = 0;
    Entries was;
    entries_make(&was, n, two);
    was.n = n;
    bool ok = colidx_file_read(&ci->f, 0, n, second ? NULL : was.p[0], second ? was.p[0] : was.p[1], was.id) &&
              cold_prefixes_readable(was.p[0], n, c->aff[0], ci->f.flags & (second ? CF_INTS2 : CF_INTS)) &&
              (!two || cold_prefixes_readable(was.p[1], n, c->aff[1], ci->f.flags & CF_INTS2));
    if (ok && ci->made >= t->root_gen && n == t->root_rows) {
        c->e = was;
        c->sorted = !second && (!two || ci->f.flags & CF_WHOLE);
        return true;
    }
    Merge m = {.c = c, .most = (size_t)(t->root_rows / 8) + 1000, .ok = true};
    if (ok) {
        entries_make(&c->e, m.most, two);
        arena_init(&m.a, 4096);
        ok = store_delta_rows(db, t, ci->made, m.most, changed, kept, &m) && m.ok && merge(&m, &was) && c->e.n == t->root_rows;
        arena_free(&m.a);
    }
    vec_free(&m.same);
    entries_free(&was);
    return ok;
}

int cold_cover_sorted(const ColdCover *c, int *col) {
    int n = 0;
    while (c->sorted && n < 2 && c->col[n] >= 0) col[n] = c->col[n], n++;
    return n;
}

/* Is one of these columns item i of k (n: how many)? */
static bool has_item(const TableKey *k, int i, const int *col, int n) {
    return i < k->n && (k->cols[i] == col[0] || (n == 2 && k->cols[i] == col[1]));
}

ColdCover *cold_cover_open(Db *db, const Table *t, const uint8_t *use, int once) {
    int col[2] = {-1, -1}, n = 0;
    for (int i = 0; i < t->ncols; i++) {
        if (!use[i] || i == t->ipk) continue;
        if (n == 2) return NULL;
        col[n++] = i;
    }
    if (!n || t->root_rows > UINT32_MAX) return NULL;
    for (int round = 0; round < 4; round++) { /* (first those that begin with the one column) */
        const bool others = round & 1, second = round & 2;
        if (second && n == 2) break;
        const size_t many = others ? t->indexes.len : t->keys.len;
        for (size_t i = 0; i < many; i++) {
            const TableKey *k = others ? &t->indexes.items[i] : &t->keys.items[i];
            if (!has_item(k, second, col, n) || (n == 2 && (!has_item(k, 1, col, n) || k->cols[0] == k->cols[1]))) continue;
            ColdIndex ci;
            if (!cold_index_open(db, t, &(Index){.k = k, .n = k->n}, &ci) || ci.f.n > UINT32_MAX || ((second || n == 2) && !(ci.f.flags & CF_TWO))) continue;
            ColdCover *c = xcalloc(1, sizeof *c);
            c->t = t;
            c->once = once;
            for (int j = 0; j < 2; j++) {
                c->col[j] = j < n ? k->cols[j + second] : -1;
                c->aff[j] = j < n ? (int)t->cols[k->cols[j + second]].aff : -1;
            }
            colidx_describe_key(t, k, c->name, sizeof c->name);
            if (fill(db, c, t, &ci, n == 2, second)) return c;
            cold_cover_free(c);
        }
    }
    return NULL;
}

/* An index of t that begins with col, with all its rows as they are. */
static bool ready(Db *db, const Table *t, int col, ColdIndex *ci) {
    for (size_t i = 0; i < t->keys.len + t->indexes.len; i++) {
        const TableKey *k = i < t->keys.len ? &t->keys.items[i] : &t->indexes.items[i - t->keys.len];
        if (k->cols[0] == col && cold_index_open(db, t, &(Index){.k = k, .n = k->n}, ci) && ci->made >= t->root_gen && ci->f.n == t->root_rows) return true;
    }
    return false;
}

bool cold_cover_ready(Db *db, const Table *t, int col) {
    ColdIndex ci;
    return ready(db, t, col, &ci) && ci.f.flags & CF_INTS;
}

static bool seen(void *ud, int64_t rowid, const uint8_t *data, uint32_t len) {
    (void)rowid, (void)data, (void)len;
    *(bool *)ud = true;
    return true;
}

int cold_has_value(Db *db, const Table *t, int col, Value v) {
    bool found = false;
    if (t->part) return -1;
    if (col < 0 || col == t->ipk) {
        if (v.type != VT_INT && v.type != VT_NULL) return -1;
        return v.type == VT_NULL ? 0 : bt_get(db->pager, t->root, v.u.i, seen, &found) ? found : -1;
    }
    ColdIndex ci;
    if (!ready(db, t, col, &ci)) return -1;
    const uint64_t p = colidx_prefix(v);
    uint64_t at, there;
    if (!colidx_key_whole(&(ColIndex){.ints = ci.f.flags & CF_INTS}, v, p) || !colidx_file_rank(&ci.f, p, false, 0, &at)) return -1;
    if (at == ci.f.n) return 0;
    return colidx_file_read(&ci.f, at, 1, &there, NULL, NULL) ? there == p : -1;
}

int64_t cold_cover_row(const ColdCover *c, size_t i, Value *vals, char (*text)[8]) {
    for (int k = 0; k < 2 && c->col[k] >= 0; k++) vals[c->col[k]] = colidx_unprefix(c->e.p[k][i], c->aff[k], text[k]);
    return c->once ? (int64_t)i + 1 : c->e.id[i];
}

size_t cold_cover_count(const ColdCover *c) { return c->e.n; }

int64_t cold_cover_alike(const ColdCover *c, int64_t rowid) { return c->once == 2 ? c->e.id[rowid] - c->e.id[rowid - 1] : 1; }

bool cold_cover_ids(Db *db, const Table *t, Need *need, Arena *a) {
    if (!need->want || !need->ids || need->nids < 1 || need->in || t->part) return false;
    uint8_t *use = arena_alloc(a, (size_t)t->ncols + 1);
    int n = 0;
    for (int c = 0; c < t->ncols; c++) {
        use[c] = need->want[c];
        n += use[c] && c != t->ipk;
    }
    const int64_t first = need->ids[0], last = need->ids[need->nids - 1];
    if (!n || n > 2 || (uint64_t)last - (uint64_t)first > 4 * t->root_rows) return false;
    ColdCover *c = cold_cover_open(db, t, use, 0);
    if (!c) return false;
    const size_t span = (size_t)(last - first) + 1;
    uint32_t *at = arena_alloc(a, sizeof *at * span); /* (1 + its entry) */
    for (size_t i = 0; i < c->e.n; i++) {
        if (c->e.id[i] >= first && c->e.id[i] <= last) at[c->e.id[i] - first] = (uint32_t)i + 1;
    }
    EntryCols *in = arena_alloc(a, sizeof *in);
    int64_t *ids = arena_alloc_raw(a, sizeof *ids * (size_t)need->nids);
    int got = 0;
    for (int k = 0; k < 2; k++) {
        in->col[k] = c->col[k];
        in->aff[k] = c->aff[k];
        if (c->col[k] >= 0) in->p[k] = arena_alloc_raw(a, sizeof *in->p[k] * (size_t)need->nids);
    }
    for (int i = 0; i < need->nids; i++) {
        const uint32_t e = at[need->ids[i] - first];
        if (!e) continue;
        for (int k = 0; k < 2; k++) {
            if (in->p[k]) in->p[k][got] = c->e.p[k][e - 1];
        }
        ids[got++] = need->ids[i];
    }
    cold_cover_free(c);
    need->ids = ids;
    need->nids = got;
    need->in = in;
    return true;
}

const char *cold_cover_name(const ColdCover *c) { return c->name; }
