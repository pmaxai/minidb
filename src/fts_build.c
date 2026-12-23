/* Making the posting index of an fts5 table and keeping it up to date
 * (fts_index.h, fts_index_int.h): new rows are appended; deleted and
 * changed ones are taken out of (and put into) the lists of their terms.
 * After many changes at once it is packed or made again. */
#include "fts_index_int.h"

#include <stdlib.h>
#include <string.h>

#include "fts.h"
#include "fts_cold.h"
#include "fts_file.h"

uint64_t fts_new_serial(void) {
    static uint64_t last;
    return __atomic_add_fetch(&last, 1, __ATOMIC_RELAXED);
}

static _Thread_local bool made; /* fts_index_made */

bool fts_index_made(void) {
    const bool m = made;
    made = false;
    return m;
}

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

void fts_pair_put(FtsIndex *ix, uint32_t a, uint32_t b, uint32_t *pos, uint16_t *tf, uint32_t n) {
    PairPost *p = pair_get(ix, a, b, true);
    free(p->pos);
    free(p->tf);
    *p = (PairPost){.n = n, .cap = n + 1, .pos = pos, .tf = tf};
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

/* The pairs of every live slot at once, from the forward index (there
 * are none yet): all (pair, slot) in slot order, sorted by pair (radix,
 * stable), then each pair's list in one go. Twice as quick as one hash
 * lookup per pair of neighbours. */
typedef struct PairAt {
    uint64_t key;
    uint32_t slot;
} PairAt;

static void pairs_all(FtsIndex *ix) {
    const size_t w = (size_t)ix->ncols + 1;
    size_t n = 0;
    for (size_t s = 0; s < ix->slots.n; s++) {
        const size_t *cs = ix->cs.items + s * w;
        for (int c = 0; ix->slots.row[s] && c < ix->ncols; c++) n += cs[c + 1] > cs[c] ? cs[c + 1] - cs[c] - 1 : 0;
    }
    if (!n) return;
    int bits = 1;
    while (bits < 32 && ((size_t)1 << bits) < ix->byid.len) bits++;
    PairAt *v = xmalloc(sizeof *v * n), *tmp = xmalloc(sizeof *tmp * n);
    size_t k = 0;
    for (size_t s = 0; s < ix->slots.n; s++) {
        const size_t *cs = ix->cs.items + s * w;
        for (int c = 0; ix->slots.row[s] && c < ix->ncols; c++) {
            for (size_t i = cs[c] + 1; i < cs[c + 1]; i++) {
                v[k++] = (PairAt){(uint64_t)ix->ids.items[i - 1] << bits | ix->ids.items[i], (uint32_t)s};
            }
        }
    }
    enum { DIGIT = 11 };
    size_t *count = xmalloc(sizeof *count * ((size_t)1 << DIGIT));
    for (int shift = 0; shift < 2 * bits; shift += DIGIT) { /* (least significant digit first) */
        memset(count, 0, sizeof *count << DIGIT);
        for (size_t i = 0; i < n; i++) count[(v[i].key >> shift) & ((1u << DIGIT) - 1)]++;
        for (size_t d = 0, sum = 0; d < (size_t)1 << DIGIT; d++) {
            const size_t c = count[d];
            count[d] = sum;
            sum += c;
        }
        for (size_t i = 0; i < n; i++) tmp[count[(v[i].key >> shift) & ((1u << DIGIT) - 1)]++] = v[i];
        PairAt *x = v;
        v = tmp, tmp = x;
    }
    free(count);
    size_t distinct = 0;
    for (size_t i = 0; i < n; i++) distinct += !i || v[i].key != v[i - 1].key;
    size_t cap = 1024;
    while (cap < 2 * (distinct + 1)) cap *= 2;
    ix->pkey = xcalloc(cap, sizeof *ix->pkey);
    ix->pval = xcalloc(cap, sizeof *ix->pval);
    ix->pcap = cap;
    vec_reserve(&ix->pairs, distinct);
    const uint64_t low = ((uint64_t)1 << bits) - 1;
    for (size_t i = 0; i < n;) {
        size_t e = i, rows = 0;
        for (; e < n && v[e].key == v[i].key; e++) rows += e == i || v[e].slot != v[e - 1].slot;
        PairPost p = {0};
        uint32_t *pos = p.r;
        uint16_t *tf = p.t;
        if (rows > 2) {
            p.cap = (uint32_t)rows;
            pos = p.pos = xmalloc(sizeof *p.pos * rows);
            tf = p.tf = xmalloc(sizeof *p.tf * rows);
        }
        for (size_t j = i; j < e; j++) {
            if (j > i && v[j].slot == v[j - 1].slot) {
                if (tf[p.n - 1] == UINT16_MAX) ix->tf_full = true;
                else tf[p.n - 1]++;
                continue;
            }
            pos[p.n] = v[j].slot;
            tf[p.n++] = 1;
        }
        const uint64_t key = ((v[i].key >> bits) << 32 | (v[i].key & low)) + 1;
        size_t at = fts_pair_slot(ix, key);
        while (ix->pkey[at]) at = (at + 1) & (cap - 1);
        ix->pkey[at] = key;
        ix->pval[at] = (uint32_t)ix->pairs.len;
        ix->pn++;
        vec_push(&ix->pairs, p);
        i = e;
    }
    free(v);
    free(tmp);
}

/* ---- rows ---- */

void fts_map_put(FtsIndex *ix, uintptr_t key, uint32_t val) {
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
void fts_map_reserve(FtsIndex *ix, size_t n) {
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
        if (ok[i]) fts_map_put(ix, ok[i], ov[i]);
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
    vec_free(&ix->len);
    slots_free(&ix->slots);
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
}

void fts_index_free(FtsIndex *ix) {
    if (!ix) return;
    fts_cold_free(ix);
    clear(ix);
    free(ix);
}

/* Slot s's number of words from its places in ids. */
static void set_len(FtsIndex *ix, size_t s) {
    const size_t *cs = ix->cs.items + s * ((size_t)ix->ncols + 1), n = cs[ix->ncols] - cs[0];
    ix->len.items[s] = n < UINT16_MAX ? (uint16_t)n : UINT16_MAX;
    if (ix->len.items[s] > ix->longest) ix->longest = ix->len.items[s];
}

/* row into slot s: its tokens into the lists and at the end of ids. */
/* pairs: its neighbours into the pair index too (else pairs_all does that
 * for all rows afterwards). */
static void row_in(FtsIndex *ix, const Table *t, uint32_t s, Row *row, Arena *a, bool pairs) {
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
        if (!pairs || !fts_pairs_on()) continue;
        for (size_t k = first + 1; k < ix->ids.len; k++) pair_add(ix, ix->ids.items[k - 1], ix->ids.items[k], s);
    }
    cs[f->ncols] = ix->ids.len;
    set_len(ix, s);
    slots_put(&ix->slots, s, row);
    fts_map_put(ix, (uintptr_t)row->vals, s);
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
    ix->len.items[s] = 0;
    map_drop(ix, (uintptr_t)ix->slots.row[s]->vals);
    slots_drop(&ix->slots, s);
}

/* The rows from position from on into new slots. */
static void add_rows(FtsIndex *ix, const Table *t, size_t from, Arena *a, bool pairs) {
    const size_t n = t->rows.len - from, w = (size_t)ix->ncols + 1, end = ix->slots.n + n;
    slots_reserve(&ix->slots, end);
    fts_map_reserve(ix, end);
    ix->cs.len = ix->slots.n * w;
    vec_reserve(&ix->cs, end * w);
    vec_reserve(&ix->len, end);
    for (size_t i = 0; i < n; i++) row_in(ix, t, (uint32_t)(ix->slots.n + i), t->rows.items[from + i], a, pairs);
    ix->cs.len = end * w;
    ix->len.len = end;
    ix->slots.n = end;
    ix->slots.live += n;
}

/* Slots numbered anew without the dead ones, whose entries may still be in
 * the lists, and ids without what no row uses. */
static void pack(FtsIndex *ix) {
    const size_t w = (size_t)ix->ncols + 1, old = ix->slots.n;
    const bool gaps = ix->slots.dead.len > 0;
    uint32_t *map = slots_pack(&ix->slots);
    VEC(uint32_t) ids = {0};
    vec_reserve(&ids, (size_t)ix->ntok + 1);
    memset(ix->mkey, 0, sizeof *ix->mkey * ix->mcap);
    for (size_t s = 0; s < old; s++) {
        const uint32_t n = map[s];
        if (n == UINT32_MAX) continue;
        const size_t *from = ix->cs.items + s * w, start = from[0], len = from[ix->ncols] - start;
        size_t *to = ix->cs.items + n * w;
        if (len) memcpy(ids.items + ids.len, ix->ids.items + start, sizeof *ids.items * len);
        for (size_t c = 0; c < w; c++) to[c] = ids.len + (from[c] - start);
        ids.len += len;
        set_len(ix, n);
        fts_map_put(ix, (uintptr_t)ix->slots.row[n]->vals, n);
    }
    for (size_t i = 0; gaps && i < ix->byid.len; i++) {
        Posting *p = ix->byid.items[i];
        list_map(p->pos, p->tf, &p->n, map);
    }
    for (size_t i = 0; gaps && i < ix->pairs.len; i++) {
        PairPost *p = &ix->pairs.items[i];
        list_map(p->cap ? p->pos : p->r, p->cap ? p->tf : p->t, &p->n, map);
    }
    free(ix->ids.items);
    ix->ids.items = ids.items, ix->ids.len = ids.len, ix->ids.cap = ids.cap;
    ix->cs.len = ix->slots.n * w;
    ix->len.len = ix->slots.n;
    free(map);
}

/* ---- bringing it up to date ---- */

/* One row's entries cost about as much as making 200 rows' (in 200,000
 * documents; the lists of frequent words are long), or as packing 1000. */
static bool update(FtsIndex *ix, const Table *t, Arena *a) {
    RowDiff d = {0};
    const size_t live = ix->slots.live;
    bool ok = slots_diff(&ix->slots, t, ix->ver, live / 2 + 16, &d) && (d.changed.len <= 16 || d.changed.len < live / 200);
    if (ok) {
        const bool lists = d.gone.len <= 16 || d.gone.len < live / 1000;
        for (size_t i = 0; i < d.changed.len; i++) {
            row_out(ix, d.changed.items[i], true);
            row_in(ix, t, d.changed.items[i], t->rows.items[d.pos.items[i]], a, true);
        }
        for (size_t i = 0; i < d.gone.len; i++) row_out(ix, d.gone.items[i], lists);
        slots_bury(&ix->slots, d.gone.items, d.gone.len);
        if (!lists || slots_sparse(&ix->slots) || ix->ids.len > (size_t)ix->ntok * 2 + 4096) pack(ix);
        if (d.from < t->rows.len) add_rows(ix, t, d.from, a, true);
    }
    rowdiff_free(&d);
    return ok;
}

/* ---- from the index stored in the file ---- */

/* Word no of f as term no of ix, with its rows (the file's row numbers are
 * the slots) and their places written into ids at each row's start. */
static bool stored_word(FtsIndex *ix, const FtsFile *f, uint32_t no, const size_t *start, uint32_t *ids) {
    FtsWord w;
    if (!fts_file_word(f, no, &w)) return false;
    Posting *p = xcalloc(1, sizeof *p + w.len + 1);
    memcpy(p->key, w.key, w.len);
    free(w.key);
    p->len = w.len;
    p->id = no;
    p->n = w.rows;
    p->cap = w.rows + 1;
    p->pos = xmalloc(sizeof *p->pos * p->cap);
    p->tf = xmalloc(sizeof *p->tf * p->cap);
    hm_put(&ix->terms, p->key, p->len, p);
    vec_push(&ix->byid, p);
    uint32_t *first = xmalloc(sizeof *first * ((size_t)w.rows + 2)), *places = NULL;
    bool ok = !w.rows || (fts_file_rows(f, &w, p->pos, p->tf) && fts_file_places(f, &w, p->tf, first, &places));
    for (uint32_t i = 0; ok && i < w.rows; i++) {
        const uint32_t r = p->pos[i];
        ix->tf_full |= p->tf[i] == UINT16_MAX;
        for (uint32_t k = first[i]; ok && k < first[i + 1]; k++) {
            ok = places[k] < f->len[r] && ids[start[r] + places[k]] == UINT32_MAX;
            if (ok) ids[start[r] + places[k]] = no;
        }
    }
    free(first);
    free(places);
    return ok;
}

bool fts_build_from(FtsIndex *ix, const Table *t, const FtsFile *f) {
    const size_t n = t->rows.len, w = (size_t)t->fts->ncols + 1;
    if (ix->slots.n || ix->byid.len || f->ncols != (uint32_t)t->fts->ncols || f->nrows != n || t->unsorted) return false;
    int64_t *rowid = xmalloc(sizeof *rowid * (n + 1));
    bool ok = fts_file_rowids(f, rowid);
    for (size_t i = 0; ok && i < n; i++) ok = rowid[i] == t->rows.items[i]->rowid;
    free(rowid);
    if (!ok) return false;
    ix->ncols = t->fts->ncols;
    /* each row's places: its words in all columns, one after the other */
    size_t *start = xmalloc(sizeof *start * (n + 1));
    start[0] = 0;
    for (size_t i = 0; i < n; i++) start[i + 1] = start[i] + f->len[i];
    vec_reserve(&ix->ids, start[n] + 1);
    ix->ids.len = start[n];
    memset(ix->ids.items, 0xFF, sizeof *ix->ids.items * start[n]);
    for (uint32_t no = 0; ok && no < f->nterms; no++) ok = stored_word(ix, f, no, start, ix->ids.items);
    for (size_t k = 0; ok && k < start[n]; k++) ok = ix->ids.items[k] != UINT32_MAX; /* (every place once) */
    if (ok) {
        slots_reserve(&ix->slots, n);
        fts_map_reserve(ix, n);
        vec_reserve(&ix->cs, n * w);
        vec_reserve(&ix->len, n);
        ix->cs.len = n * w;
        ix->len.len = n;
        for (size_t s = 0; s < n; s++) {
            size_t *cs = ix->cs.items + s * w;
            cs[0] = start[s];
            for (int c = 0; c < ix->ncols; c++) cs[c + 1] = cs[c] + fts_file_len(f, (uint32_t)s, (uint32_t)c);
            set_len(ix, s);
            slots_put(&ix->slots, s, t->rows.items[s]);
            fts_map_put(ix, (uintptr_t)t->rows.items[s]->vals, (uint32_t)s);
        }
        ix->slots.n = ix->slots.live = n;
        if (fts_pairs_on()) pairs_all(ix);
        ix->ntok = (int64_t)f->ntok;
        ix->ver = t->version;
        ix->serial = fts_new_serial();
    }
    free(start);
    if (!ok) { /* (damaged: made from the rows after all) */
        clear(ix);
        hm_init(&ix->terms, false);
    }
    return ok;
}

bool fts_index_is(const FtsIndex *ix, const Table *t) {
    return !ix->cold && ix->ver == t->version && ix->slots.live == t->rows.len;
}

FtsIndex *fts_index_sync(CacheSet *cs, const Table *t, Arena *a) {
    FtsIndex *ix = cs->fts;
    if (ix && ix->cold) return ix;
    if (ix && ix->ver == t->version && ix->slots.live == t->rows.len) return ix;
    if (!ix) {
        ix = cs->fts = xcalloc(1, sizeof *ix);
        ix->cset = cs;
        hm_init(&ix->terms, false);
    }
    ix->ncols = t->fts->ncols;
    if (!ix->slots.n || !update(ix, t, a)) {
        clear(ix);
        hm_init(&ix->terms, false);
        add_rows(ix, t, 0, a, false);
        if (fts_pairs_on()) pairs_all(ix);
        if (t->uid && t->rows.len >= STORED_INDEX_ROWS) made = true;
    }
    ix->ver = t->version;
    ix->serial = fts_new_serial();
    return ix;
}
