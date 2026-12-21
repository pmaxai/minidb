/* Posting index for fts5 tables: see fts_index.h. */
#include "fts_index_int.h"

#include <stdlib.h>
#include <string.h>

#include "fts.h"
#include "fts_cold.h"
#include "methods.h"

int64_t fts_index_tokens(const FtsIndex *ix) { return ix->ntok; }

bool fts_index_on(void) {
    static _Thread_local int on = -1;
    if (on < 0) on = strcmp(default_method("text_index"), "scan") != 0;
    return on;
}

bool fts_index_pair_rows(const FtsIndex *ix, uint32_t a, uint32_t b, const uint32_t **pos, const uint16_t **tf,
                         size_t *n) {
    static const uint32_t no_rows[1] = {0};
    static const uint16_t no_tf[1] = {0};
    *pos = no_rows;
    *tf = no_tf;
    *n = 0;
    if (ix->tf_full || a == FQ_ID_ANY || b == FQ_ID_ANY || !fts_pairs_on()) return false;
    if (a == FQ_ID_NONE || b == FQ_ID_NONE) return true; /* (a word no row holds) */
    if (ix->cold) fts_cold_need_pair((FtsIndex *)ix, a, b); /* (lazily, as its words) */
    if (!ix->pcap) return true;
    uint64_t key = ((uint64_t)a << 32 | b) + 1;
    for (size_t i = fts_pair_slot(ix, key); ix->pkey[i]; i = (i + 1) & (ix->pcap - 1)) {
        if (ix->pkey[i] != key) continue;
        const PairPost *p = &ix->pairs.items[ix->pval[i]];
        *pos = p->cap ? p->pos : p->r;
        *tf = p->cap ? p->tf : p->t;
        *n = p->n;
        return true;
    }
    return !ix->cold; /* (cold: the file's bytes made no sense) */
}

/* The id of a plain (not prefix) term, FQ_ID_NONE if no row holds it. */
static uint32_t plain_id(FtsIndex *ix, const FqTerm *t) {
    void *v;
    if (ix->cold && t->len) fts_cold_need(ix, t->text, t->len, false);
    if (!hm_get(&ix->terms, t->text, t->len, &v)) return FQ_ID_NONE;
    return ((const Posting *)v)->id;
}

FtsIndex *fts_index_get(const Table *t, Arena *a) {
    if (!t->fts || !fts_index_on()) return NULL;
    CacheSet *cs = cache_use(t);
    if (!cs) return NULL;
    cache_build_lock(cs);
    FtsIndex *ix = fts_index_sync(cs, t, a);
    cache_build_unlock(cs);
    return ix;
}

long fts_index_row_of(const FtsIndex *ix, const Value *vals) {
    if (!ix->mcap) return -1;
    uintptr_t key = (uintptr_t)vals;
    for (size_t i = fts_map_slot(ix, key); ix->mkey[i]; i = (i + 1) & (ix->mcap - 1)) {
        if (ix->mkey[i] == key) return (long)ix->mval[i];
    }
    return -1;
}

void fts_index_prefetch(const FtsIndex *ix, size_t r, bool ids) {
    if (ix->cold) return;
    const size_t *k = ix->cs.items + r * ((size_t)ix->ncols + 1);
    if (ids) __builtin_prefetch(ix->ids.items + *k);
    else __builtin_prefetch(k);
}

const uint32_t *fts_index_row_col(const FtsIndex *ix, size_t r, int c, size_t *n) {
    if (ix->cold) return fts_cold_row_col(ix, r, c, n);
    size_t k = r * ((size_t)ix->ncols + 1) + (size_t)c;
    *n = ix->cs.items[k + 1] - ix->cs.items[k];
    return ix->ids.items + ix->cs.items[k];
}

size_t fts_index_term_rows(const FtsIndex *ix, uint32_t id, const uint32_t **pos, const uint16_t **tf) {
    if (id >= ix->byid.len || ix->tf_full) return 0;
    const Posting *p = ix->byid.items[id];
    *pos = p->pos;
    *tf = p->tf;
    return p->n;
}

bool fts_index_has_tf(const FtsIndex *ix) { return !ix->tf_full; }

size_t fts_index_nterms(const FtsIndex *ix) { return ix->byid.len; }

size_t fts_index_row_len(const FtsIndex *ix, size_t r) {
    if (ix->cold) return fts_cold_row_len(ix, r);
    if (ix->len.items[r] < UINT16_MAX) return ix->len.items[r];
    const size_t *cs = ix->cs.items + r * ((size_t)ix->ncols + 1);
    return cs[ix->ncols] - cs[0];
}

size_t fts_index_nslots(const FtsIndex *ix) { return ix->cold ? fts_cold_nslots(ix) : ix->slots.n; }
bool fts_index_live(const FtsIndex *ix, size_t r) { return ix->cold ? fts_cold_live(ix, r) : ix->slots.row[r] != NULL; }
int64_t fts_index_nrows(const FtsIndex *ix) { return ix->cold ? fts_cold_nrows(ix) : (int64_t)ix->slots.live; }
bool fts_index_is_cold(const FtsIndex *ix) { return ix->cold != NULL; }

const uint32_t *fts_index_slots(const FtsIndex *ix, const uint32_t *pos, size_t n, Arena *a) {
    return ix->cold ? pos : slots_of_positions(&ix->slots, pos, n, a);
}

void fts_index_positions(const FtsIndex *ix, uint32_t *slots, size_t n) {
    if (!ix->cold) slots_to_positions(&ix->slots, slots, n);
}

static int cmp_post(const void *x, const void *y) {
    const Posting *a = *(Posting *const *)x, *b = *(Posting *const *)y;
    size_t n = a->len < b->len ? a->len : b->len;
    int c = memcmp(a->key, b->key, n);
    return c ? c : (a->len > b->len) - (a->len < b->len);
}

static void ensure_sorted(FtsIndex *ix) {
    if (__atomic_load_n(&ix->sorted, __ATOMIC_ACQUIRE)) return;
    cache_build_lock(ix->cset);
    if (!ix->sorted) {
        Posting **v = xcalloc(ix->byid.len + 1, sizeof *v);
        if (ix->byid.len) memcpy(v, ix->byid.items, sizeof *v * ix->byid.len);
        ix->nsorted = ix->byid.len;
        qsort(v, ix->nsorted, sizeof *v, cmp_post);
        __atomic_store_n(&ix->sorted, v, __ATOMIC_RELEASE);
    }
    cache_build_unlock(ix->cset);
}

/* The terms starting with t->text: sorted[*lo .. return). */
static size_t prefix_range(FtsIndex *ix, const FqTerm *t, size_t *lo_out) {
    ensure_sorted(ix);
    size_t lo = 0, hi = ix->nsorted;
    while (lo < hi) { /* first term >= prefix */
        size_t mid = (lo + hi) / 2;
        const Posting *p = ix->sorted[mid];
        size_t n = p->len < t->len ? p->len : t->len;
        int c = memcmp(p->key, t->text, n);
        if (c < 0 || (c == 0 && p->len < t->len)) lo = mid + 1;
        else hi = mid;
    }
    *lo_out = lo;
    size_t i = lo;
    while (i < ix->nsorted && ix->sorted[i]->len >= t->len && memcmp(ix->sorted[i]->key, t->text, t->len) == 0) i++;
    return i;
}

void fts_index_resolve(const FtsIndex *cix, FqTerm *t, Arena *a) {
    FtsIndex *ix = (FtsIndex *)cix; /* the prefix order is built lazily */
    if (t->serial == ix->serial) return;
    t->serial = ix->serial;
    t->bits = NULL;
    t->nbits = 0;
    if (t->prefix && t->len == 0) {
        t->id = FQ_ID_ANY;
        return;
    }
    if (ix->cold) fts_cold_need(ix, t->text, t->len, t->prefix);
    if (!t->prefix) {
        void *v;
        t->id = hm_get(&ix->terms, t->text, t->len, &v) ? ((Posting *)v)->id : FQ_ID_NONE;
        return;
    }
    t->id = FQ_ID_NONE;
    size_t lo, hi = prefix_range(ix, t, &lo);
    uint32_t nb = (uint32_t)ix->byid.len;
    uint64_t *bits = arena_alloc(a, sizeof(uint64_t) * ((size_t)nb / 64 + 1));
    for (size_t i = lo; i < hi; i++) {
        uint32_t id = ix->sorted[i]->id;
        bits[id >> 6] |= 1ull << (id & 63);
    }
    t->bits = bits;
    t->nbits = nb;
}

static FtsCand none(void) {
    static const uint32_t z = 0;
    return (FtsCand){&z, 0, false};
}

static FtsCand intersect(FtsCand x, FtsCand y, Arena *a) {
    if (x.all) return y;
    if (y.all) return x;
    uint32_t *o = arena_alloc_raw(a, sizeof *o * ((x.n < y.n ? x.n : y.n) + 1));
    size_t i = 0, j = 0, k = 0;
    while (i < x.n && j < y.n) {
        if (x.pos[i] < y.pos[j]) i++;
        else if (x.pos[i] > y.pos[j]) j++;
        else {
            o[k++] = x.pos[i];
            i++;
            j++;
        }
    }
    return (FtsCand){o, k, false};
}

static FtsCand unite(FtsCand x, FtsCand y, Arena *a) {
    if (x.all || y.all) return (FtsCand){NULL, 0, true};
    if (!x.n) return y;
    if (!y.n) return x;
    uint32_t *o = arena_alloc_raw(a, sizeof *o * (x.n + y.n));
    size_t i = 0, j = 0, k = 0;
    while (i < x.n || j < y.n) {
        if (j >= y.n || (i < x.n && x.pos[i] < y.pos[j])) o[k++] = x.pos[i++];
        else if (i >= x.n || y.pos[j] < x.pos[i]) o[k++] = y.pos[j++];
        else {
            o[k++] = x.pos[i++];
            j++;
        }
    }
    return (FtsCand){o, k, false};
}

/* x without the rows of y (x all: kept as is, a superset). */
static FtsCand subtract(FtsCand x, FtsCand y, Arena *a) {
    if (y.all) return none();
    if (x.all || !y.n) return x;
    uint32_t *o = arena_alloc_raw(a, sizeof *o * (x.n + 1));
    size_t i = 0, j = 0, k = 0;
    while (i < x.n) {
        while (j < y.n && y.pos[j] < x.pos[i]) j++;
        if (j < y.n && y.pos[j] == x.pos[i]) i++;
        else o[k++] = x.pos[i++];
    }
    return (FtsCand){o, k, false};
}

bool fts_cands_exact(const FqNode *q) {
    switch (q->kind) {
    case FQ_AND:
    case FQ_OR:
    case FQ_NOT: return fts_cands_exact(q->l) && fts_cands_exact(q->r);
    case FQ_PHRASE: return q->nphrases == 1 && q->near < 0 && !q->caret && !q->cols && q->phrases[0].nterms == 1;
    }
    return false;
}

Posting *const *fts_term_postings(FtsIndex *ix, const FqTerm *t, size_t *n, Arena *a) {
    if (t->prefix) {
        size_t lo;
        const size_t hi = prefix_range(ix, t, &lo);
        *n = hi - lo;
        return ix->sorted + lo;
    }
    void *v;
    Posting **p = arena_alloc(a, sizeof *p);
    *n = hm_get(&ix->terms, t->text, t->len, &v);
    if (*n) *p = v;
    return p;
}

/* Rows containing the term (for a prefix: any term starting with it). */
static FtsCand term_rows(FtsIndex *ix, const FqTerm *t, Arena *a) {
    if (ix->cold && t->len) fts_cold_need(ix, t->text, t->len, t->prefix);
    if (!t->prefix) {
        void *v;
        if (!hm_get(&ix->terms, t->text, t->len, &v)) return none();
        Posting *p = v;
        return (FtsCand){p->pos, p->n, false};
    }
    if (t->len == 0) return (FtsCand){NULL, 0, true};
    size_t lo, hi = prefix_range(ix, t, &lo);
    if (hi - lo <= 1) return hi > lo ? (FtsCand){ix->sorted[lo]->pos, ix->sorted[lo]->n, false} : none();
    size_t w = hi - lo, total = 0;
    for (size_t i = lo; i < hi; i++) total += ix->sorted[i]->n;
    const size_t nslots = fts_index_nslots(ix);
    if (total * 64 >= nslots) {
        /* many rows: a bitmap of the table's rows, read back in order */
        size_t nw = (nslots + 63) / 64, k = 0;
        uint64_t *bm = arena_alloc(a, sizeof *bm * (nw + 1));
        for (size_t i = lo; i < hi; i++) {
            const Posting *p = ix->sorted[i];
            for (uint32_t e = 0; e < p->n; e++) bm[p->pos[e] >> 6] |= 1ull << (p->pos[e] & 63);
        }
        uint32_t *o = arena_alloc_raw(a, sizeof *o * (total + 1));
        for (size_t x = 0; x < nw; x++) {
            for (uint64_t v = bm[x]; v; v &= v - 1) o[k++] = (uint32_t)(x * 64 + (size_t)__builtin_ctzll(v));
        }
        return (FtsCand){o, k, false};
    }
    /* else the words' rows merged pairwise, level by level: each row is
     * copied log(words) times instead of once per word after it */
    FtsCand *l = arena_alloc_raw(a, sizeof *l * w);
    for (size_t i = 0; i < w; i++) l[i] = (FtsCand){ix->sorted[lo + i]->pos, ix->sorted[lo + i]->n, false};
    while (w > 1) {
        size_t o = 0;
        for (size_t i = 0; i + 1 < w; i += 2) l[o++] = unite(l[i], l[i + 1], a);
        if (w % 2) l[o++] = l[w - 1];
        w = o;
    }
    return l[0];
}

FtsCand fts_index_phrase(const FtsIndex *cix, const FqPhrase *cph, Arena *a) {
    FtsIndex *ix = (FtsIndex *)cix; /* the prefix order is built lazily */
    FqPhrase *ph = (FqPhrase *)cph;  /* (its answer is remembered in it) */
    if (ph->nterms == 0) return none();
    /* the scan's narrowing and bm25's phrase count ask for the same rows */
    if (ph->cix == ix && ph->cserial == ix->serial) return (FtsCand){ph->cpos, ph->cn, ph->call};
    FtsCand r = {NULL, 0, true};
    bool plain = ph->nterms >= 2 && !ix->tf_full && fts_pairs_on();
    for (int j = 0; j < ph->nterms && plain; j++) plain = !ph->terms[j].prefix;
    if (plain) {
        /* rows where each word stands right before the next: a superset
         * of the phrase's rows (exact for two words in any column) */
        for (int j = 0; j + 1 < ph->nterms && (r.all || r.n); j++) {
            const uint32_t *pos;
            const uint16_t *tf;
            size_t n;
            if (!fts_index_pair_rows(ix, plain_id(ix, &ph->terms[j]), plain_id(ix, &ph->terms[j + 1]), &pos, &tf, &n)) break;
            r = intersect(r, (FtsCand){pos, n, false}, a);
        }
    } else {
        for (int j = 0; j < ph->nterms && (r.all || r.n); j++) r = intersect(r, term_rows(ix, &ph->terms[j], a), a);
    }
    ph->cix = ix;
    ph->cserial = ix->serial;
    ph->cpos = r.pos;
    ph->cn = r.n;
    ph->call = r.all;
    return r;
}

FtsCand fts_index_candidates(const FtsIndex *ix, const FqNode *q, Arena *a) {
    switch (q->kind) {
    case FQ_AND: return intersect(fts_index_candidates(ix, q->l, a), fts_index_candidates(ix, q->r, a), a);
    case FQ_OR: return unite(fts_index_candidates(ix, q->l, a), fts_index_candidates(ix, q->r, a), a);
    case FQ_NOT: /* l's rows without r's, when r's rows are exactly its matches */
        if (!fts_cands_exact(q->r)) return fts_index_candidates(ix, q->l, a);
        return subtract(fts_index_candidates(ix, q->l, a), fts_index_candidates(ix, q->r, a), a);
    case FQ_PHRASE: break;
    }
    /* a NEAR group needs every phrase; column filters and ^ only narrow
     * further, which the exact test does */
    FtsCand r = {NULL, 0, true};
    for (int i = 0; i < q->nphrases && (r.all || r.n); i++) r = intersect(r, fts_index_phrase(ix, &q->phrases[i], a), a);
    if (q->nphrases == 0) return none();
    return r;
}
