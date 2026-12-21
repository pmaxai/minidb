/* Posting index for fts5 tables: see fts_index.h. */
#include "fts_index.h"
#include "cacheset.h"

#include <stdlib.h>
#include <string.h>

#include "fts.h"
#include "hashmap.h"
#include "methods.h"
#include "util.h"

typedef struct Posting {
    uint32_t *pos;
    uint16_t *tf;   /* per row: the term's count (saturates: FtsIndex.tf_full) */
    uint32_t n, cap;
    uint32_t id;
    uint32_t len;   /* term bytes */
    char key[];     /* the term (not terminated) */
} Posting;

/* Rows holding term a right before term b (in one column), with how
 * often: 2-word phrases read these instead of testing every row with
 * both words. Most pairs occur in one or two rows: those stay inline. */
typedef struct PairPost {
    uint32_t n, cap;     /* cap 0: rows in r/t (n ≤ 2) */
    uint32_t r[2];
    uint16_t t[2];
    uint32_t *pos;
    uint16_t *tf;
} PairPost;

struct FtsIndex {
    uint64_t ver;
    size_t nrows;
    uint64_t serial;   /* changes whenever terms or rows change */
    int ncols;
    HashMap terms;     /* term → Posting* */
    VEC(Posting *) byid;
    CacheSet *cset;    /* the set it is in (its build lock) */
    Posting **sorted;  /* by term bytes, for prefix queries (lazy) */
    size_t nsorted;
    int64_t ntok;
    bool tf_full;      /* some count reached UINT16_MAX */
    /* forward index: column c of row r is ids[cs[r * ncols + c] ..
     * cs[r * ncols + c + 1]); cs has nrows * ncols + 1 entries */
    VEC(uint32_t) ids;
    VEC(size_t) cs;
    Row **rows;        /* the indexed rows, each with a reference held */
    size_t rows_cap;
    /* row values pointer → row position (open addressing, 0 = empty) */
    uintptr_t *mkey;
    uint32_t *mval;
    size_t mcap;
    /* adjacent pairs: (a << 32 | b) + 1 → pairs[] index (0 = empty) */
    uint64_t *pkey;
    uint32_t *pval;
    size_t pcap, pn;
    VEC(PairPost) pairs;
};

static uint64_t next_serial;

typedef struct Builder {
    FtsIndex *ix;
    uint32_t row;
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
    if (p->n && p->pos[p->n - 1] == b->row) {
        if (p->tf[p->n - 1] == UINT16_MAX) ix->tf_full = true;
        else p->tf[p->n - 1]++;
        return 0;
    }
    if (p->n == p->cap) {
        p->cap = p->cap ? p->cap * 2 : 4;
        p->pos = xrealloc(p->pos, sizeof *p->pos * p->cap);
        p->tf = xrealloc(p->tf, sizeof *p->tf * p->cap);
    }
    p->tf[p->n] = 1;
    p->pos[p->n++] = b->row;
    return 0;
}

static size_t map_slot(const FtsIndex *ix, uintptr_t key) {
    uint64_t h = (uint64_t)key * 0x9E3779B97F4A7C15ull;
    return (size_t)(h >> 20) & (ix->mcap - 1);
}

static void map_put(FtsIndex *ix, uintptr_t key, uint32_t val) {
    size_t i = map_slot(ix, key);
    while (ix->mkey[i]) i = (i + 1) & (ix->mcap - 1);
    ix->mkey[i] = key;
    ix->mval[i] = val;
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
    for (size_t r = 0; r < ix->nrows; r++) row_unref(ix->rows[r]);
    free(ix->rows);
    ix->rows = NULL;
    ix->rows_cap = 0;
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
    ix->nrows = 0;
}

void fts_index_free(FtsIndex *ix) {
    if (!ix) return;
    clear(ix);
    free(ix);
}

int64_t fts_index_tokens(const FtsIndex *ix) { return ix->ntok; }

static bool enabled(void) {
    static _Thread_local int on = -1;
    if (on < 0) on = strcmp(default_method("text_index"), "scan") != 0;
    return on;
}

/* The pair index (MINIDB_FTS_PAIRS=0: without it, for measurements). */
static bool pairs_on(void) {
    static _Thread_local int on = -1;
    if (on < 0) {
        const char *e = getenv("MINIDB_FTS_PAIRS");
        on = !(e && strcmp(e, "0") == 0);
    }
    return on;
}

static size_t pair_slot(const FtsIndex *ix, uint64_t key) {
    uint64_t h = key * 0x9E3779B97F4A7C15ull;
    return (size_t)(h >> 23) & (ix->pcap - 1);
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
        size_t j = pair_slot(ix, ok[i]);
        while (ix->pkey[j]) j = (j + 1) & (cap - 1);
        ix->pkey[j] = ok[i];
        ix->pval[j] = ov[i];
    }
    free(ok);
    free(ov);
}

/* One more occurrence of a right before b in row r (rows come in
 * ascending order). */
static void pair_add(FtsIndex *ix, uint32_t a, uint32_t b, uint32_t r) {
    if ((ix->pn + 1) * 2 > ix->pcap) pair_grow(ix);
    uint64_t key = ((uint64_t)a << 32 | b) + 1;
    size_t i = pair_slot(ix, key);
    while (ix->pkey[i] && ix->pkey[i] != key) i = (i + 1) & (ix->pcap - 1);
    if (!ix->pkey[i]) {
        ix->pkey[i] = key;
        ix->pval[i] = (uint32_t)ix->pairs.len;
        ix->pn++;
        vec_push(&ix->pairs, ((PairPost){0}));
    }
    PairPost *p = &ix->pairs.items[ix->pval[i]];
    uint32_t *pos = p->cap ? p->pos : p->r;
    uint16_t *tf = p->cap ? p->tf : p->t;
    if (p->n && pos[p->n - 1] == r) {
        if (tf[p->n - 1] == UINT16_MAX) ix->tf_full = true;
        else tf[p->n - 1]++;
        return;
    }
    if (!p->cap && p->n == 2) { /* inline → arrays */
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
    pos = p->cap ? p->pos : p->r;
    tf = p->cap ? p->tf : p->t;
    pos[p->n] = r;
    tf[p->n++] = 1;
}

bool fts_index_pair_rows(const FtsIndex *ix, uint32_t a, uint32_t b, const uint32_t **pos, const uint16_t **tf,
                         size_t *n) {
    static const uint32_t no_rows[1] = {0};
    static const uint16_t no_tf[1] = {0};
    *pos = no_rows;
    *tf = no_tf;
    *n = 0;
    if (ix->tf_full || a == FQ_ID_ANY || b == FQ_ID_ANY || !pairs_on()) return false;
    if (a == FQ_ID_NONE || b == FQ_ID_NONE || !ix->pcap) return true; /* (a word no row holds) */
    uint64_t key = ((uint64_t)a << 32 | b) + 1;
    for (size_t i = pair_slot(ix, key); ix->pkey[i]; i = (i + 1) & (ix->pcap - 1)) {
        if (ix->pkey[i] != key) continue;
        const PairPost *p = &ix->pairs.items[ix->pval[i]];
        *pos = p->cap ? p->pos : p->r;
        *tf = p->cap ? p->tf : p->t;
        *n = p->n;
        break;
    }
    return true;
}

/* The id of a plain (not prefix) term, FQ_ID_NONE if no row holds it. */
static uint32_t plain_id(const FtsIndex *ix, const FqTerm *t) {
    void *v;
    if (!hm_get(&ix->terms, t->text, t->len, &v)) return FQ_ID_NONE;
    return ((const Posting *)v)->id;
}

/* Indexes rows ix->nrows .. t->rows.len (the new rows at the end). */
static void add_rows(FtsIndex *ix, const Table *t, Arena *a) {
    const FtsTable *f = t->fts;
    size_t n = t->rows.len;
    if (n > ix->rows_cap) {
        ix->rows_cap = n + n / 2 + 16;
        ix->rows = xrealloc(ix->rows, sizeof *ix->rows * ix->rows_cap);
    }
    map_reserve(ix, n);
    if (ix->cs.len) ix->cs.len--; /* the end mark is the next row's start */
    Builder b = {ix, 0};
    for (size_t r = ix->nrows; r < n; r++) {
        Row *row = t->rows.items[r];
        b.row = (uint32_t)r;
        for (int c = 0; c < f->ncols; c++) {
            vec_push(&ix->cs, ix->ids.len);
            Value v = row->vals[c];
            if (f->unindexed[c] || v.type == VT_NULL) continue;
            /* as fts_match.c's tokenize_row: numbers as their text */
            if (v.type != VT_TEXT && v.type != VT_BLOB) v = value_to_text(a, v);
            size_t first = ix->ids.len;
            fts_tokenize(f->tok, v.u.s, v.n, &b, add_token);
            if (!pairs_on()) continue;
            for (size_t k = first + 1; k < ix->ids.len; k++) pair_add(ix, ix->ids.items[k - 1], ix->ids.items[k], b.row);
        }
        row_ref(row);
        ix->rows[r] = row;
        map_put(ix, (uintptr_t)row->vals, (uint32_t)r);
    }
    vec_push(&ix->cs, ix->ids.len);
    ix->nrows = n;
}

/* Did t only gain rows at the end since the index was built? The rows
 * the index holds cannot have been freed, so equal pointers are the same
 * (immutable) rows. */
static bool only_appended(const FtsIndex *ix, const Table *t) {
    if (t->rows.len < ix->nrows) return false;
    return ix->nrows == 0 || memcmp(t->rows.items, ix->rows, sizeof *ix->rows * ix->nrows) == 0;
}

static FtsIndex *up_to_date(CacheSet *cs, const Table *t, Arena *a) {
    const FtsTable *f = t->fts;
    FtsIndex *ix = cs->fts;
    if (ix && ix->ver == t->version && ix->nrows == t->rows.len) return ix;
    if (!ix) {
        ix = cs->fts = xcalloc(1, sizeof *ix);
        ix->cset = cs;
        hm_init(&ix->terms, false);
    } else if (!only_appended(ix, t)) {
        clear(ix);
        hm_init(&ix->terms, false);
    }
    ix->ncols = f->ncols;
    if (t->rows.len > ix->nrows || !ix->cs.len) add_rows(ix, t, a);
    ix->ver = t->version;
    ix->serial = __atomic_add_fetch(&next_serial, 1, __ATOMIC_RELAXED);
    return ix;
}

FtsIndex *fts_index_get(const Table *t, Arena *a) {
    if (!t->fts || !enabled()) return NULL;
    CacheSet *cs = cache_use(t);
    if (!cs) return NULL;
    cache_build_lock(cs);
    FtsIndex *ix = up_to_date(cs, t, a);
    cache_build_unlock(cs);
    return ix;
}

long fts_index_row_of(const FtsIndex *ix, const Value *vals) {
    if (!ix->mcap) return -1;
    uintptr_t key = (uintptr_t)vals;
    for (size_t i = map_slot(ix, key); ix->mkey[i]; i = (i + 1) & (ix->mcap - 1)) {
        if (ix->mkey[i] == key) return (long)ix->mval[i];
    }
    return -1;
}

void fts_index_prefetch(const FtsIndex *ix, size_t r, bool ids) {
    const size_t *k = ix->cs.items + r * (size_t)ix->ncols;
    if (ids) __builtin_prefetch(ix->ids.items + *k);
    else __builtin_prefetch(k);
}

const uint32_t *fts_index_row_col(const FtsIndex *ix, size_t r, int c, size_t *n) {
    size_t k = r * (size_t)ix->ncols + (size_t)c;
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
    return ix->cs.items[(r + 1) * (size_t)ix->ncols] - ix->cs.items[r * (size_t)ix->ncols];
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

/* Rows containing the term (for a prefix: any term starting with it). */
static FtsCand term_rows(FtsIndex *ix, const FqTerm *t, Arena *a) {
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
    if (total * 64 >= ix->nrows) {
        /* many rows: a bitmap of the table's rows, read back in order */
        size_t nw = (ix->nrows + 63) / 64, k = 0;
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
    bool plain = ph->nterms >= 2 && !ix->tf_full && pairs_on();
    for (int j = 0; j < ph->nterms && plain; j++) plain = !ph->terms[j].prefix;
    if (plain) {
        /* rows where each word stands right before the next: a superset
         * of the phrase's rows (exact for two words in any column) */
        for (int j = 0; j + 1 < ph->nterms && (r.all || r.n); j++) {
            const uint32_t *pos;
            const uint16_t *tf;
            size_t n;
            fts_index_pair_rows(ix, plain_id(ix, &ph->terms[j]), plain_id(ix, &ph->terms[j + 1]), &pos, &tf, &n);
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
