/* The rows of two words that stand next to each other, for phrases
 * (fts_index_int.h). A search asks for one pair: it is found from the rows
 * that hold both words, and kept; once finding them one by one has cost half
 * as much as all of them would, all are made. When many rows have been
 * loaded, they are made at the end of that (fts_pairs_loaded): searches
 * come next. */
#include "fts_index_int.h"

#include <stdlib.h>
#include <string.h>

#include "fts_cold.h"

bool fts_pairs_on(void) {
    static _Thread_local int on = -1;
    if (on < 0) {
        const char *e = getenv("MINIDB_FTS_PAIRS");
        on = !(e && strcmp(e, "0") == 0);
    }
    return on;
}

/* ---- lists of their own ---- */

static size_t slot_of(const FtsPairs *p, uint64_t key) {
    size_t i = (size_t)(key * 0x9E3779B97F4A7C15ull >> 23) & (p->cap - 1);
    while (p->key[i] && p->key[i] != key) i = (i + 1) & (p->cap - 1);
    return i;
}

static uint64_t key_of(uint32_t a, uint32_t b) { return ((uint64_t)a << 32 | b) + 1; }

static PairPost *own_list(const FtsPairs *p, uint32_t a, uint32_t b) {
    if (!p->n) return NULL;
    const size_t i = slot_of(p, key_of(a, b));
    return p->key[i] ? &p->lists.items[p->val[i]] : NULL;
}

/* A list for a pair that has none; what is in it is the pair's from here on. */
static PairPost *new_list(FtsPairs *p, uint32_t a, uint32_t b, PairPost list) {
    if ((p->n + 1) * 2 > p->cap) {
        const FtsPairs was = *p;
        p->cap = was.cap ? was.cap * 2 : 256;
        p->key = xcalloc(p->cap, sizeof *p->key);
        p->val = xcalloc(p->cap, sizeof *p->val);
        for (size_t i = 0; i < was.cap; i++) {
            if (!was.key[i]) continue;
            const size_t at = slot_of(p, was.key[i]);
            p->key[at] = was.key[i];
            p->val[at] = was.val[i];
        }
        free(was.key);
        free(was.val);
    }
    const size_t at = slot_of(p, key_of(a, b));
    p->key[at] = key_of(a, b);
    p->val[at] = (uint32_t)p->lists.len;
    p->n++;
    vec_push(&p->lists, list);
    return &p->lists.items[p->lists.len - 1];
}

void fts_pair_put(FtsIndex *ix, uint32_t a, uint32_t b, uint32_t *pos, uint16_t *tf, uint32_t n) {
    PairPost *p = own_list(&ix->pairs, a, b);
    const PairPost list = {.n = n, .cap = n + 1, .pos = pos, .tf = tf};
    if (!p) {
        new_list(&ix->pairs, a, b, list);
        return;
    }
    free(p->pos);
    free(p->tf);
    *p = list;
}

/* ---- every pair ---- */

typedef struct Neighbour {
    uint32_t term, slot;
} Neighbour;

/* v's pairs (n of them, in the order of their earlier term's or the rows'
 * slots) sorted into buckets by a term, whose starts are in `start`; stable. */
static uint32_t *bucket_starts(const uint32_t *count, uint32_t nterms) {
    uint32_t *start = xmalloc(sizeof *start * ((size_t)nterms + 1)), sum = 0;
    for (uint32_t t = 0; t < nterms; t++) start[t] = sum, sum += count[t];
    start[nterms] = sum;
    return start;
}

/* From the forward index: neighbours sorted by the later word, then by the
 * earlier one (both stable, so rows ascend), then each pair's rows. */
static AllPairs *make_all(FtsIndex *ix) {
    const size_t w = (size_t)ix->ncols + 1;
    const uint32_t nterms = (uint32_t)ix->byid.len, *ids = ix->ids.items;
    uint32_t *before = xcalloc((size_t)nterms + 1, sizeof *before), *after = xcalloc((size_t)nterms + 1, sizeof *after);
    size_t n = 0;
    for (size_t s = 0; s < ix->slots.n; s++) {
        const size_t *cs = ix->cs.items + s * w;
        for (int c = 0; ix->slots.row[s] && c < ix->ncols; c++) {
            for (size_t k = cs[c] + 1; k < cs[c + 1]; k++) before[ids[k - 1]]++, after[ids[k]]++, n++;
        }
    }
    if (n >= UINT32_MAX) {
        free(before);
        free(after);
        return NULL;
    }
    AllPairs *all = xcalloc(1, sizeof *all);
    Neighbour *by = xmalloc(sizeof *by * (n + 1)), *v = xmalloc(sizeof *v * (n + 1));
    uint32_t *at = bucket_starts(after, nterms);
    for (size_t s = 0; s < ix->slots.n; s++) {
        const size_t *cs = ix->cs.items + s * w;
        for (int c = 0; ix->slots.row[s] && c < ix->ncols; c++) {
            for (size_t k = cs[c] + 1; k < cs[c + 1]; k++) by[at[ids[k]]++] = (Neighbour){ids[k - 1], (uint32_t)s};
        }
    }
    free(at);
    uint32_t *start = bucket_starts(before, nterms);
    at = xmalloc(sizeof *at * ((size_t)nterms + 1));
    memcpy(at, start, sizeof *at * ((size_t)nterms + 1));
    for (uint32_t b = 0, i = 0; b < nterms; b++) {
        for (const uint32_t end = i + after[b]; i < end; i++) v[at[by[i].term]++] = (Neighbour){b, by[i].slot};
    }
    free(at);
    free(by);
    free(before);
    free(after);
    all->nterms = nterms;
    all->first = xmalloc(sizeof *all->first * ((size_t)nterms + 1));
    all->second = xmalloc(sizeof *all->second * (n + 1));
    all->start = xmalloc(sizeof *all->start * (n + 1));
    all->pos = xmalloc(sizeof *all->pos * (n + 1));
    all->tf = xmalloc(sizeof *all->tf * (n + 1));
    uint32_t np = 0, rows = 0;
    for (uint32_t a = 0; a < nterms; a++) {
        all->first[a] = np;
        for (uint32_t i = start[a]; i < start[a + 1]; i++) {
            const bool same = i > start[a] && v[i].term == v[i - 1].term;
            if (!same) all->second[np] = v[i].term, all->start[np++] = rows;
            if (!same || v[i].slot != v[i - 1].slot) all->pos[rows] = v[i].slot, all->tf[rows++] = 1;
            else if (all->tf[rows - 1] == UINT16_MAX) ix->tf_full = true;
            else all->tf[rows - 1]++;
        }
    }
    all->first[nterms] = np;
    all->start[np] = rows;
    all->second = xrealloc(all->second, sizeof *all->second * ((size_t)np + 1));
    all->start = xrealloc(all->start, sizeof *all->start * ((size_t)np + 1));
    free(start);
    free(v);
    return all;
}

/* The number of pair (a, b) in all; −1: no row had it. */
static long pair_no(const AllPairs *all, uint32_t a, uint32_t b) {
    if (a >= all->nterms) return -1;
    const uint32_t from = all->first[a], n = all->first[a + 1] - from, at = fts_list_find(all->second + from, n, b);
    return at < n && all->second[from + at] == b ? (long)(from + at) : -1;
}

void fts_pairs_free(FtsPairs *p) {
    for (size_t i = 0; i < p->lists.len; i++) {
        free(p->lists.items[i].pos);
        free(p->lists.items[i].tf);
    }
    vec_free(&p->lists);
    free(p->key);
    free(p->val);
    if (p->all) {
        free(p->all->first);
        free(p->all->second);
        free(p->all->start);
        free(p->all->pos);
        free(p->all->tf);
        free(p->all);
    }
    *p = (FtsPairs){.base = p->base};
}

/* ---- upkeep ---- */

/* The list to change for (a, b); NULL if the pair is not kept, or (with
 * make false) has no rows. */
static PairPost *list_to_change(FtsIndex *ix, uint32_t a, uint32_t b, bool make) {
    FtsPairs *p = &ix->pairs;
    PairPost *own = own_list(p, a, b);
    if (own || !p->all) return own;
    const long no = pair_no(p->all, a, b);
    if (no < 0 && !make) return NULL;
    PairPost list = {0};
    if (no >= 0) {
        const uint32_t from = p->all->start[no];
        list.n = p->all->start[no + 1] - from;
        list.cap = list.n + 2;
        list.pos = xmalloc(sizeof *list.pos * list.cap);
        list.tf = xmalloc(sizeof *list.tf * list.cap);
        memcpy(list.pos, p->all->pos + from, sizeof *list.pos * list.n);
        memcpy(list.tf, p->all->tf + from, sizeof *list.tf * list.n);
    }
    return new_list(p, a, b, list);
}

void fts_pair_add(FtsIndex *ix, uint32_t a, uint32_t b, uint32_t s) {
    PairPost *p = list_to_change(ix, a, b, true);
    if (!p) return;
    if (p->n == p->cap) {
        p->cap = p->cap ? p->cap * 2 : 2;
        p->pos = xrealloc(p->pos, sizeof *p->pos * p->cap);
        p->tf = xrealloc(p->tf, sizeof *p->tf * p->cap);
    }
    fts_list_count(ix, p->pos, p->tf, &p->n, s);
}

void fts_pair_drop(FtsIndex *ix, uint32_t a, uint32_t b, uint32_t s) {
    PairPost *p = list_to_change(ix, a, b, false);
    if (p) fts_list_drop(p->pos, p->tf, &p->n, s);
}

/* ---- finding them ---- */

/* How often a is right before b in slot s. */
static uint32_t pair_in_row(const FtsIndex *ix, uint32_t s, uint32_t a, uint32_t b) {
    const size_t *cs = ix->cs.items + (size_t)s * ((size_t)ix->ncols + 1);
    const uint32_t *ids = ix->ids.items;
    uint32_t n = 0;
    for (int c = 0; c < ix->ncols; c++) {
        for (size_t k = cs[c] + 1; k < cs[c + 1]; k++) n += ids[k - 1] == a && ids[k] == b;
    }
    return n;
}

/* The rows of a right before b, from the rows that hold both words. */
static void find_one(FtsIndex *ix, uint32_t a, uint32_t b) {
    const Posting *few = ix->byid.items[a], *many = ix->byid.items[b];
    if (few->n > many->n) few = ix->byid.items[b], many = ix->byid.items[a];
    uint32_t *pos = xmalloc(sizeof *pos * ((size_t)few->n + 1)), n = 0;
    uint16_t *tf = xmalloc(sizeof *tf * ((size_t)few->n + 1));
    for (uint32_t i = 0, j = 0; i < few->n; i++) {
        const uint32_t s = few->pos[i];
        uint32_t step = 1; /* (on to s in steps that double, then back by halves) */
        while (j + step < many->n && many->pos[j + step] < s) j += step, step *= 2;
        j += fts_list_find(many->pos + j, many->n - j < step + 1 ? many->n - j : step + 1, s);
        if (j == many->n) break;
        ix->pairs.work += 10;
        if (many->pos[j] != s) continue;
        ix->pairs.work += 45 + ix->len.items[s];
        const uint32_t k = pair_in_row(ix, s, a, b);
        if (!k) continue;
        if (k >= UINT16_MAX) ix->tf_full = true;
        pos[n] = s, tf[n++] = (uint16_t)(k < UINT16_MAX ? k : UINT16_MAX);
    }
    fts_pair_put(ix, a, b, pos, tf, n);
}

/* The rows of (a, b) as they are kept; false: the pair is not. */
static bool kept(const FtsPairs *p, const AllPairs *all, uint32_t a, uint32_t b, const uint32_t **pos, const uint16_t **tf, size_t *n) {
    const PairPost *own = own_list(p, a, b);
    if (own) {
        *n = own->n;
        if (own->n) *pos = own->pos, *tf = own->tf;
        return true;
    }
    if (!all) return false;
    const long no = pair_no(all, a, b);
    if (no < 0) return true;
    *pos = all->pos + all->start[no];
    *tf = all->tf + all->start[no];
    *n = all->start[no + 1] - all->start[no];
    return true;
}

/* t's index in memory, if it has none though many of its words came by
 * INSERTs since it was made, or with the last one's `added` rows. */
static FtsIndex *without_pairs(const Table *t, size_t added) {
    enum { WORDS_MIN = 50000 };
    CacheSet *cs = t->fts && fts_pairs_on() ? cache_peek(t) : NULL;
    FtsIndex *ix = cs ? cs->fts : NULL;
    if (!ix || ix->cold || ix->pairs.all || ix->tf_full || ix->ids.len < WORDS_MIN) return NULL;
    return (ix->ids.len - ix->pairs.base) * 3 >= ix->ids.len || added * 3 >= t->rows.len ? ix : NULL;
}

bool fts_pairs_wanted(const Table *t, size_t added) { return without_pairs(t, added) != NULL; }

void fts_pairs_loaded(const Table *t, size_t added) {
    FtsIndex *ix = without_pairs(t, added);
    if (!ix || !fts_index_is(ix, t)) return;
    cache_build_lock(ix->cset);
    if (!ix->pairs.all) __atomic_store_n(&ix->pairs.all, make_all(ix), __ATOMIC_RELEASE);
    cache_build_unlock(ix->cset);
}

bool fts_pair_find(FtsIndex *ix, uint32_t a, uint32_t b, const uint32_t **pos, const uint16_t **tf, size_t *n) {
    enum { HALF_OF_ALL_NS = 10 }; /* half of what make_all takes per word of the rows */
    FtsPairs *p = &ix->pairs;
    if (ix->cold) { /* (one thread's own) */
        fts_cold_need_pair(ix, a, b);
        return kept(p, NULL, a, b, pos, tf, n);
    }
    const AllPairs *all = __atomic_load_n(&p->all, __ATOMIC_ACQUIRE);
    if (all) return kept(p, all, a, b, pos, tf, n); /* (nothing changes any more but by writers) */
    cache_build_lock(ix->cset); /* (other threads may read the index, too) */
    if (!kept(p, p->all, a, b, pos, tf, n)) {
        if (p->work > (uint64_t)ix->ids.len * HALF_OF_ALL_NS) __atomic_store_n(&p->all, make_all(ix), __ATOMIC_RELEASE);
        if (!p->all) find_one(ix, a, b);
        kept(p, p->all, a, b, pos, tf, n);
    }
    cache_build_unlock(ix->cset);
    return !ix->tf_full;
}
