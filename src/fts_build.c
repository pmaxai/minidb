/* Making the posting index of an fts5 table and keeping it up to date
 * (fts_index.h, fts_index_int.h): new rows are appended; deleted and
 * changed ones are taken out of (and put into) the lists of their terms.
 * After many changes at once it is packed or made again. */
#include "fts_index_int.h"

#include <stdlib.h>
#include <string.h>

#include "fts.h"

static uint64_t next_serial;

/* ---- lists of slots with counts ---- */

/* The first of the n slots in pos that is not below s. */
static uint32_t find(const uint32_t *pos, uint32_t n, uint32_t s) {
    if (!n || pos[n - 1] <= s) return n && pos[n - 1] == s ? n - 1 : n;
    uint32_t lo = 0, hi = n - 1;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (pos[mid] < s) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

/* One more of slot s in a list (room for one more entry). */
static void list_insert(FtsIndex *ix, uint32_t *pos, uint16_t *tf, uint32_t *n, uint32_t s) {
    uint32_t at = find(pos, *n, s);
    if (at < *n && pos[at] == s) {
        if (tf[at] == UINT16_MAX) ix->tf_full = true;
        else tf[at]++;
        return;
    }
    memmove(pos + at + 1, pos + at, sizeof *pos * (*n - at));
    memmove(tf + at + 1, tf + at, sizeof *tf * (*n - at));
    pos[at] = s;
    tf[at] = 1;
    ++*n;
}

static inline void list_count(FtsIndex *ix, uint32_t *pos, uint16_t *tf, uint32_t *n, uint32_t s) {
    if (*n && pos[*n - 1] >= s) {
        list_insert(ix, pos, tf, n, s);
    } else { /* (rows come in order when there are many) */
        pos[*n] = s;
        tf[(*n)++] = 1;
    }
}

/* Slot s out of a list (it may be gone already: a word that is twice in
 * the row). */
static void list_drop(uint32_t *pos, uint16_t *tf, uint32_t *n, uint32_t s) {
    uint32_t at = find(pos, *n, s);
    if (at == *n || pos[at] != s) return;
    --*n;
    memmove(pos + at, pos + at + 1, sizeof *pos * (*n - at));
    memmove(tf + at, tf + at + 1, sizeof *tf * (*n - at));
}

/* The slots of a list renumbered; those that are gone (UINT32_MAX) leave. */
static void list_map(uint32_t *pos, uint16_t *tf, uint32_t *n, const uint32_t *map) {
    uint32_t o = 0;
    for (uint32_t i = 0; i < *n; i++) {
        uint32_t s = map[pos[i]];
        pos[o] = s, tf[o] = tf[i];
        o += s != UINT32_MAX;
    }
    *n = o;
}

/* ---- tokens ---- */

typedef struct Builder {
    FtsIndex *ix;
    uint32_t slot;
} Builder;

static int add_token(void *ctx, const char *tok, size_t len, size_t start, size_t end) {
    (void)start;
    (void)end;
    Builder *b = ctx;
    FtsIndex *ix = b->ix;
    void *v;
    Posting *p;
    ix->ntok++;
    if (hm_get(&ix->terms, tok, len, &v)) {
        p = v;
    } else {
        p = xcalloc(1, sizeof *p + len + 1);
        p->len = (uint32_t)len;
        p->id = (uint32_t)ix->byid.len;
        memcpy(p->key, tok, len);
        hm_put(&ix->terms, tok, len, p);
        vec_push(&ix->byid, p);
        free(ix->sorted); /* a new term: the prefix order is rebuilt */
        ix->sorted = NULL;
        ix->nsorted = 0;
    }
    vec_push(&ix->ids, p->id);
    if (p->n == p->cap) {
        p->cap = p->cap ? p->cap * 2 : 4;
        p->pos = xrealloc(p->pos, sizeof *p->pos * p->cap);
        p->tf = xrealloc(p->tf, sizeof *p->tf * p->cap);
    }
    list_count(ix, p->pos, p->tf, &p->n, b->slot);
    return 0;
}

/* ---- adjacent pairs ---- */

bool fts_pairs_on(void) {
    static _Thread_local int on = -1;
    if (on < 0) {
        const char *e = getenv("MINIDB_FTS_PAIRS");
        on = !(e && strcmp(e, "0") == 0);
    }
    return on;
}

static void pair_grow(FtsIndex *ix) {
    size_t ocap = ix->pcap, cap = ocap ? ocap * 2 : 1024;
    uint64_t *ok = ix->pkey;
    uint32_t *ov = ix->pval;
    ix->pkey = xcalloc(cap, sizeof *ix->pkey);
    ix->pval = xcalloc(cap, sizeof *ix->pval);
    ix->pcap = cap;
    for (size_t i = 0; i < ocap; i++) {
        if (!ok[i]) continue;
        size_t j = fts_pair_slot(ix, ok[i]);
        while (ix->pkey[j]) j = (j + 1) & (cap - 1);
        ix->pkey[j] = ok[i];
        ix->pval[j] = ov[i];
    }
    free(ok);
    free(ov);
}

/* The entry of a right before b, NULL if there is none. */
static PairPost *pair_get(FtsIndex *ix, uint32_t a, uint32_t b, bool make) {
    if (make && (ix->pn + 1) * 2 > ix->pcap) pair_grow(ix);
    if (!ix->pcap) return NULL;
    uint64_t key = ((uint64_t)a << 32 | b) + 1;
    size_t i = fts_pair_slot(ix, key);
    while (ix->pkey[i] && ix->pkey[i] != key) i = (i + 1) & (ix->pcap - 1);
    if (!ix->pkey[i]) {
        if (!make) return NULL;
        ix->pkey[i] = key;
        ix->pval[i] = (uint32_t)ix->pairs.len;
        ix->pn++;
        vec_push(&ix->pairs, ((PairPost){0}));
    }
    return &ix->pairs.items[ix->pval[i]];
}

/* One more occurrence of a right before b in slot s. */
static void pair_add(FtsIndex *ix, uint32_t a, uint32_t b, uint32_t s) {
    PairPost *p = pair_get(ix, a, b, true);
    if (!p->cap && p->n == 2 && p->r[0] != s && p->r[1] != s) { /* inline → arrays */
        p->cap = 8;
        p->pos = xmalloc(sizeof *p->pos * p->cap);
        p->tf = xmalloc(sizeof *p->tf * p->cap);
        memcpy(p->pos, p->r, sizeof p->r);
        memcpy(p->tf, p->t, sizeof p->t);
    } else if (p->cap && p->n == p->cap) {
        p->cap *= 2;
        p->pos = xrealloc(p->pos, sizeof *p->pos * p->cap);
        p->tf = xrealloc(p->tf, sizeof *p->tf * p->cap);
    }
    list_count(ix, p->cap ? p->pos : p->r, p->cap ? p->tf : p->t, &p->n, s);
}

/* ---- rows ---- */

static void map_put(FtsIndex *ix, uintptr_t key, uint32_t val) {
    size_t i = fts_map_slot(ix, key);
    while (ix->mkey[i]) i = (i + 1) & (ix->mcap - 1);
    ix->mkey[i] = key;
    ix->mval[i] = val;
}

static void map_drop(FtsIndex *ix, uintptr_t key) {
    const size_t mask = ix->mcap - 1;
    size_t i = fts_map_slot(ix, key);
    while (ix->mkey[i] != key) {
        if (!ix->mkey[i]) return;
        i = (i + 1) & mask;
    }
    for (size_t j = i;;) { /* the ones after it move up where they may */
        ix->mkey[i] = 0;
        size_t home;
        do {
            j = (j + 1) & mask;
            if (!ix->mkey[j]) return;
            home = fts_map_slot(ix, ix->mkey[j]);
        } while (((j - home) & mask) < ((j - i) & mask));
        ix->mkey[i] = ix->mkey[j];
        ix->mval[i] = ix->mval[j];
        i = j;
    }
}

/* Room for n rows in the pointer map (load at most 1/2). */
static void map_reserve(FtsIndex *ix, size_t n) {
    if (n * 2 <= ix->mcap) return;
    size_t cap = ix->mcap ? ix->mcap : 64;
    while (n * 2 > cap) cap *= 2;
    uintptr_t *ok = ix->mkey;
    uint32_t *ov = ix->mval;
    size_t ocap = ix->mcap;
    ix->mkey = xcalloc(cap, sizeof *ix->mkey);
    ix->mval = xcalloc(cap, sizeof *ix->mval);
    ix->mcap = cap;
    for (size_t i = 0; i < ocap; i++) {
        if (ok[i]) map_put(ix, ok[i], ov[i]);
    }
    free(ok);
    free(ov);
}

static void clear(FtsIndex *ix) {
    for (size_t i = 0; i < ix->byid.len; i++) {
        free(ix->byid.items[i]->pos);
        free(ix->byid.items[i]->tf);
        free(ix->byid.items[i]);
    }
    ix->tf_full = false;
    vec_free(&ix->byid);
    hm_free(&ix->terms);
    free(ix->sorted);
    ix->sorted = NULL;
    ix->nsorted = 0;
    ix->ntok = 0;
    vec_free(&ix->ids);
    vec_free(&ix->cs);
    for (size_t s = 0; s < ix->nslots; s++) {
        if (ix->rows[s]) row_unref(ix->rows[s]);
    }
    free(ix->rows);
    ix->rows = NULL;
    ix->rows_cap = 0;
    vec_free(&ix->dead);
    free(ix->mkey);
    free(ix->mval);
    ix->mkey = NULL;
    ix->mval = NULL;
    ix->mcap = 0;
    for (size_t i = 0; i < ix->pairs.len; i++) {
        free(ix->pairs.items[i].pos);
        free(ix->pairs.items[i].tf);
    }
    vec_free(&ix->pairs);
    free(ix->pkey);
    free(ix->pval);
    ix->pkey = NULL;
    ix->pval = NULL;
    ix->pcap = ix->pn = 0;
    ix->nslots = ix->nlive = 0;
}

void fts_index_free(FtsIndex *ix) {
    if (!ix) return;
    clear(ix);
    free(ix);
}

/* row into slot s: its tokens into the lists and at the end of ids. */
static void row_in(FtsIndex *ix, const Table *t, uint32_t s, Row *row, Arena *a) {
    const FtsTable *f = t->fts;
    Builder b = {ix, s};
    size_t *cs = ix->cs.items + (size_t)s * ((size_t)f->ncols + 1);
    for (int c = 0; c < f->ncols; c++) {
        cs[c] = ix->ids.len;
        Value v = row->vals[c];
        if (f->unindexed[c] || v.type == VT_NULL) continue;
        /* as fts_match.c's tokenize_row: numbers as their text */
        if (v.type != VT_TEXT && v.type != VT_BLOB) v = value_to_text(a, v);
        size_t first = ix->ids.len;
        fts_tokenize(f->tok, v.u.s, v.n, &b, add_token);
        if (!fts_pairs_on()) continue;
        for (size_t k = first + 1; k < ix->ids.len; k++) pair_add(ix, ix->ids.items[k - 1], ix->ids.items[k], s);
    }
    cs[f->ncols] = ix->ids.len;
    row_ref(row);
    ix->rows[s] = row;
    map_put(ix, (uintptr_t)row->vals, s);
}

/* The row of slot s goes; lists: out of the lists of its terms, too (else
 * pack does that). */
static void row_out(FtsIndex *ix, uint32_t s, bool lists) {
    const size_t *cs = ix->cs.items + (size_t)s * ((size_t)ix->ncols + 1);
    const uint32_t *ids = ix->ids.items;
    ix->ntok -= (int64_t)(cs[ix->ncols] - cs[0]);
    for (size_t k = cs[0]; lists && k < cs[ix->ncols]; k++) {
        Posting *p = ix->byid.items[ids[k]];
        list_drop(p->pos, p->tf, &p->n, s);
    }
    for (int c = 0; lists && c < ix->ncols; c++) {
        for (size_t k = cs[c] + 1; k < cs[c + 1]; k++) {
            PairPost *p = pair_get(ix, ids[k - 1], ids[k], false);
            if (p) list_drop(p->cap ? p->pos : p->r, p->cap ? p->tf : p->t, &p->n, s);
        }
    }
    map_drop(ix, (uintptr_t)ix->rows[s]->vals);
    row_unref(ix->rows[s]);
    ix->rows[s] = NULL;
}

/* The rows from position from on into new slots. */
static void add_rows(FtsIndex *ix, const Table *t, size_t from, Arena *a) {
    const size_t n = t->rows.len - from, end = ix->nslots + n;
    if (end > ix->rows_cap) {
        ix->rows_cap = end + end / 2 + 16;
        ix->rows = xrealloc(ix->rows, sizeof *ix->rows * ix->rows_cap);
    }
    map_reserve(ix, end);
    ix->cs.len = ix->nslots * ((size_t)ix->ncols + 1);
    vec_reserve(&ix->cs, end * ((size_t)ix->ncols + 1));
    for (size_t i = 0; i < n; i++) row_in(ix, t, (uint32_t)(ix->nslots + i), t->rows.items[from + i], a);
    ix->cs.len = end * ((size_t)ix->ncols + 1);
    ix->nslots = end;
    ix->nlive += n;
}

/* Slots numbered anew without the dead ones, whose entries may still be in
 * the lists, and ids without what no row uses. */
static void pack(FtsIndex *ix) {
    const size_t w = (size_t)ix->ncols + 1;
    uint32_t *map = xmalloc(sizeof *map * (ix->nslots + 1)), n = 0;
    VEC(uint32_t) ids = {0};
    vec_reserve(&ids, (size_t)ix->ntok + 1);
    memset(ix->mkey, 0, sizeof *ix->mkey * ix->mcap);
    for (size_t s = 0; s < ix->nslots; s++) {
        map[s] = UINT32_MAX;
        if (!ix->rows[s]) continue;
        const size_t *from = ix->cs.items + s * w, start = from[0], len = from[ix->ncols] - start;
        size_t *to = ix->cs.items + n * w;
        if (len) memcpy(ids.items + ids.len, ix->ids.items + start, sizeof *ids.items * len);
        for (size_t c = 0; c < w; c++) to[c] = ids.len + (from[c] - start);
        ids.len += len;
        ix->rows[n] = ix->rows[s];
        map_put(ix, (uintptr_t)ix->rows[n]->vals, n);
        map[s] = n++;
    }
    for (size_t i = 0; ix->dead.len && i < ix->byid.len; i++) {
        Posting *p = ix->byid.items[i];
        list_map(p->pos, p->tf, &p->n, map);
    }
    for (size_t i = 0; ix->dead.len && i < ix->pairs.len; i++) {
        PairPost *p = &ix->pairs.items[i];
        list_map(p->cap ? p->pos : p->r, p->cap ? p->tf : p->t, &p->n, map);
    }
    free(ix->ids.items);
    ix->ids.items = ids.items, ix->ids.len = ids.len, ix->ids.cap = ids.cap;
    ix->nslots = n;
    ix->cs.len = n * w;
    vec_clear(&ix->dead);
    free(map);
}

/* ---- bringing it up to date ---- */

/* How t's rows differ from the live slots. */
typedef struct Diff {
    VEC(uint32_t) gone;    /* slots, ascending */
    VEC(uint32_t) changed; /* slots whose row has another content now, … */
    VEC(uint32_t) pos;     /* … and where that is in the table */
    size_t from;           /* the table's rows from here on are new */
} Diff;

static void diff_free(Diff *d) {
    vec_free(&d->gone);
    vec_free(&d->changed);
    vec_free(&d->pos);
}

/* The index's rows cannot have been freed, so equal pointers are the same
 * (immutable) rows. False: a row was put between others, or more than most
 * changed. */
static bool find_diff(const FtsIndex *ix, const Table *t, size_t most, Diff *d) {
    enum { RUN = 512 };
    Row *const *now = t->rows.items;
    const size_t n = t->rows.len;
    size_t i = 0, s = 0, k = 0; /* the next row of the table, slot, entry of dead */
    while (s < ix->nslots) {
        size_t end = k < ix->dead.len ? ix->dead.items[k] : ix->nslots; /* (live up to here) */
        while (s < end) {
            size_t m = end - s < n - i ? end - s : n - i;
            if (m > RUN) m = RUN;
            if (m && memcmp(ix->rows + s, now + i, sizeof *now * m) == 0) {
                s += m, i += m;
                continue;
            }
            while (m && ix->rows[s] == now[i]) s++, i++, m--;
            if (i < n && ix->rows[s]->rowid > now[i]->rowid) return false;
            if (d->gone.len + d->changed.len >= most) return false;
            if (i < n && ix->rows[s]->rowid == now[i]->rowid) {
                vec_push(&d->changed, (uint32_t)s);
                vec_push(&d->pos, (uint32_t)i);
                i++;
            } else {
                vec_push(&d->gone, (uint32_t)s);
            }
            s++;
        }
        s = end + 1, k++; /* (past the dead one) */
    }
    d->from = i;
    return true;
}

/* One row's entries cost about as much as making 200 rows' (in 200,000
 * documents; the lists of frequent words are long), or as packing 1000. */
static bool update(FtsIndex *ix, const Table *t, Arena *a) {
    Diff d = {0};
    bool ok = find_diff(ix, t, ix->nlive / 2 + 16, &d) && (d.changed.len <= 16 || d.changed.len < ix->nlive / 200);
    if (ok) {
        const bool lists = d.gone.len <= 16 || d.gone.len < ix->nlive / 1000;
        for (size_t i = 0; i < d.changed.len; i++) {
            row_out(ix, d.changed.items[i], true);
            row_in(ix, t, d.changed.items[i], t->rows.items[d.pos.items[i]], a);
        }
        for (size_t i = 0; i < d.gone.len; i++) row_out(ix, d.gone.items[i], lists);
        if (d.gone.len) { /* merged from the end */
            size_t x = ix->dead.len, y = d.gone.len;
            vec_reserve(&ix->dead, x + y);
            ix->dead.len = x + y;
            for (size_t o = x + y; y > 0; o--) {
                if (x && ix->dead.items[x - 1] > d.gone.items[y - 1]) ix->dead.items[o - 1] = ix->dead.items[--x];
                else ix->dead.items[o - 1] = d.gone.items[--y];
            }
            ix->nlive -= d.gone.len;
        }
        if (!lists || ix->dead.len > ix->nlive / 16 + 64 || ix->ids.len > (size_t)ix->ntok * 2 + 4096) pack(ix);
        if (d.from < t->rows.len) add_rows(ix, t, d.from, a);
    }
    diff_free(&d);
    return ok;
}

FtsIndex *fts_index_sync(CacheSet *cs, const Table *t, Arena *a) {
    FtsIndex *ix = cs->fts;
    if (ix && ix->ver == t->version && ix->nlive == t->rows.len) return ix;
    if (!ix) {
        ix = cs->fts = xcalloc(1, sizeof *ix);
        ix->cset = cs;
        hm_init(&ix->terms, false);
    }
    ix->ncols = t->fts->ncols;
    if (!ix->nslots || !update(ix, t, a)) {
        clear(ix);
        hm_init(&ix->terms, false);
        add_rows(ix, t, 0, a);
    }
    ix->ver = t->version;
    ix->serial = __atomic_add_fetch(&next_serial, 1, __ATOMIC_RELAXED);
    return ix;
}
