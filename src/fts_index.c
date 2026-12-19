/* Posting index for fts5 tables: see fts_index.h. */
#include "fts_index.h"

#include <stdlib.h>
#include <string.h>

#include "fts.h"
#include "fts_query.h"
#include "hashmap.h"
#include "methods.h"
#include "util.h"

typedef struct Posting {
    uint32_t *pos;
    uint32_t n, cap;
    uint32_t len;   /* term bytes (the key lives in the hash map) */
    const char *key;
} Posting;

struct FtsIndex {
    uint64_t ver;
    size_t nrows;
    HashMap terms;      /* term → Posting* */
    Posting **sorted;   /* by term bytes, for prefix queries (lazy) */
    size_t nsorted;
    int64_t ntok;
};

typedef struct Builder {
    FtsIndex *ix;
    uint32_t row;
} Builder;

static int add_token(void *ctx, const char *tok, size_t len, size_t start, size_t end) {
    (void)start;
    (void)end;
    Builder *b = ctx;
    void *v;
    Posting *p;
    b->ix->ntok++;
    if (hm_get(&b->ix->terms, tok, len, &v)) {
        p = v;
        if (p->n && p->pos[p->n - 1] == b->row) return 0;
    } else {
        p = xcalloc(1, sizeof *p);
        p->len = (uint32_t)len;
        hm_put(&b->ix->terms, tok, len, p);
    }
    if (p->n == p->cap) {
        p->cap = p->cap ? p->cap * 2 : 4;
        p->pos = xrealloc(p->pos, sizeof *p->pos * p->cap);
    }
    p->pos[p->n++] = b->row;
    return 0;
}

static void clear(FtsIndex *ix) {
    const HmEntry *e;
    for (size_t i = 0; hm_next(&ix->terms, &i, &e);) {
        Posting *p = e->value;
        free(p->pos);
        free(p);
    }
    hm_free(&ix->terms);
    free(ix->sorted);
    ix->sorted = NULL;
    ix->nsorted = 0;
    ix->ntok = 0;
}

void fts_index_free(FtsIndex *ix) {
    if (!ix) return;
    clear(ix);
    free(ix);
}

int64_t fts_index_tokens(const FtsIndex *ix) { return ix->ntok; }

static bool enabled(void) {
    static int on = -1;
    if (on < 0) on = strcmp(default_method("text_index"), "scan") != 0;
    return on;
}

FtsIndex *fts_index_get(const Table *t, Arena *a) {
    FtsTable *f = t->fts;
    if (!f || !enabled()) return NULL;
    FtsIndex *ix = f->index;
    if (ix && ix->ver == t->version && ix->nrows == t->rows.len) return ix;
    if (!ix) ix = f->index = xcalloc(1, sizeof *ix);
    else clear(ix);
    hm_init(&ix->terms, false);
    Builder b = {ix, 0};
    for (size_t r = 0; r < t->rows.len; r++) {
        const Value *row = t->rows.items[r]->vals;
        b.row = (uint32_t)r;
        for (int c = 0; c < f->ncols; c++) {
            if (f->unindexed[c] || row[c].type == VT_NULL) continue;
            Value v = row[c];
            /* as fts_match.c's tokenize_row: numbers as their text */
            if (v.type != VT_TEXT && v.type != VT_BLOB) v = value_to_text(a, v);
            fts_tokenize(f->tok, v.u.s, v.n, &b, add_token);
        }
    }
    ix->ver = t->version;
    ix->nrows = t->rows.len;
    return ix;
}

static int cmp_post(const void *x, const void *y) {
    const Posting *a = *(Posting *const *)x, *b = *(Posting *const *)y;
    size_t n = a->len < b->len ? a->len : b->len;
    int c = memcmp(a->key, b->key, n);
    return c ? c : (a->len > b->len) - (a->len < b->len);
}

static void ensure_sorted(FtsIndex *ix) {
    if (ix->sorted) return;
    ix->sorted = xcalloc(ix->terms.len + 1, sizeof *ix->sorted);
    const HmEntry *e;
    for (size_t i = 0; hm_next(&ix->terms, &i, &e);) {
        Posting *p = e->value;
        p->key = e->key;
        ix->sorted[ix->nsorted++] = p;
    }
    qsort(ix->sorted, ix->nsorted, sizeof *ix->sorted, cmp_post);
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

/* Rows containing the term (for a prefix: any term starting with it). */
static FtsCand term_rows(FtsIndex *ix, const FqTerm *t, Arena *a) {
    if (!t->prefix) {
        void *v;
        if (!hm_get(&ix->terms, t->text, t->len, &v)) return none();
        Posting *p = v;
        return (FtsCand){p->pos, p->n, false};
    }
    if (t->len == 0) return (FtsCand){NULL, 0, true};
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
    FtsCand r = none();
    for (size_t i = lo; i < ix->nsorted; i++) {
        const Posting *p = ix->sorted[i];
        if (p->len < t->len || memcmp(p->key, t->text, t->len) != 0) break;
        r = unite(r, (FtsCand){p->pos, p->n, false}, a);
    }
    return r;
}

FtsCand fts_index_phrase(const FtsIndex *cix, const FqPhrase *ph, Arena *a) {
    FtsIndex *ix = (FtsIndex *)cix; /* the prefix order is built lazily */
    if (ph->nterms == 0) return none();
    FtsCand r = {NULL, 0, true};
    for (int j = 0; j < ph->nterms && (r.all || r.n); j++) r = intersect(r, term_rows(ix, &ph->terms[j], a), a);
    return r;
}

FtsCand fts_index_candidates(const FtsIndex *ix, const FqNode *q, Arena *a) {
    switch (q->kind) {
    case FQ_AND: return intersect(fts_index_candidates(ix, q->l, a), fts_index_candidates(ix, q->r, a), a);
    case FQ_OR: return unite(fts_index_candidates(ix, q->l, a), fts_index_candidates(ix, q->r, a), a);
    case FQ_NOT: return fts_index_candidates(ix, q->l, a);
    case FQ_PHRASE: break;
    }
    /* a NEAR group needs every phrase; column filters and ^ only narrow
     * further, which the exact test does */
    FtsCand r = {NULL, 0, true};
    for (int i = 0; i < q->nphrases && (r.all || r.n); i++) r = intersect(r, fts_index_phrase(ix, &q->phrases[i], a), a);
    if (q->nphrases == 0) return none();
    return r;
}
