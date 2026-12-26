/* A column's values in the order of a column index, so that a range of the
 * index reads them one after the other, and their running sums, so that it
 * need not read them at all (colcache_ordered in colcache.h). */
#include "colcache_int.h"
#include "bigmem.h"
#include "threads.h"
#include "util.h"

#include <stdlib.h>
#include <string.h>

/* The column's values in the order of the ColIndex on icol (its positions
 * array base, n rows, at Table.version version). */
typedef struct OrdCopy {
    int icol;
    const uint32_t *base;
    size_t n;
    uint64_t version, want;
    size_t want_rows; /* … wanted for so many rows at that version */
    uint8_t *kind;
    int64_t *iv;
    bool summed;      /* sum and nulls have been made, or cannot be (sum NULL) */
    int64_t *sum;     /* sum[i]: of the first i values */
    uint32_t *nulls;  /* … how many of them are NULL (NULL: none at all) */
} OrdCopy;

void ordcopy_free(ColCache *c) {
    for (int k = 0; k < c->nord; k++) {
        OrdCopy *o = &c->ord[k];
        mem_free(o->kind);
        mem_free(o->iv);
        mem_free(o->sum);
        mem_free(o->nulls);
    }
    free(c->ord);
}

typedef struct FillJob {
    OrdCopy *o;
    const Table *t;
    const ColCache *from; /* the copy in table order if it is up to date (else NULL: from the rows) */
    int col;
    size_t lo, hi;
} FillJob;

static void *fill_run(void *arg) {
    const FillJob *j = arg;
    const uint32_t *pos = j->o->base;
    uint8_t *kind = j->o->kind;
    int64_t *iv = j->o->iv;
    if (j->from) {
        for (size_t x = j->lo; x < j->hi; x++) {
            if (x + 16 < j->hi) __builtin_prefetch(&j->from->iv[pos[x + 16]]);
            kind[x] = j->from->kind[pos[x]];
            iv[x] = j->from->iv[pos[x]];
        }
        return NULL;
    }
    Row *const *items = j->t->rows.items;
    for (size_t x = j->lo; x < j->hi; x++) {
        if (x + 48 < j->hi) { /* the row pointer, then the row's value */
            __builtin_prefetch(&items[pos[x + 48]]);
            __builtin_prefetch(&items[pos[x + 24]]->vals[j->col]);
        }
        kind[x] = colcache_kind(items[pos[x]]->vals[j->col], &iv[x]);
    }
    return NULL;
}

static void fill(OrdCopy *o, const Table *t, const ColCache *from, int col) {
    enum { MIN_ROWS = 1 << 16 };
    int nt = threads_shared_jobs();
    if ((size_t)nt > o->n / MIN_ROWS) nt = (int)(o->n / MIN_ROWS);
    if (nt < 1) nt = 1;
    FillJob *jobs = xmalloc(sizeof *jobs * (size_t)nt);
    for (int k = 0; k < nt; k++) jobs[k] = (FillJob){o, t, from, col, o->n * (size_t)k / (size_t)nt, o->n * (size_t)(k + 1) / (size_t)nt};
    threads_shared(jobs, sizeof *jobs, nt, fill_run);
    free(jobs);
}

/* The running sums, if every value is an integer or NULL and no sum of any
 * of them can overflow. */
static void sum_up(OrdCopy *o) {
    o->summed = true;
    uint64_t most = 0;
    size_t nulls = 0;
    for (size_t i = 0; i < o->n; i++) {
        if (o->kind[i] > 1) return;
        nulls += o->kind[i] == 0;
        const uint64_t a = o->iv[i] < 0 ? 0 - (uint64_t)o->iv[i] : (uint64_t)o->iv[i];
        if (a > most) most = a;
    }
    if (o->n && most > (uint64_t)INT64_MAX / o->n) return;
    o->sum = mem_alloc(sizeof *o->sum * (o->n + 1));
    if (nulls) o->nulls = mem_alloc(sizeof *o->nulls * (o->n + 1));
    int64_t sum = 0;
    uint32_t none = 0;
    for (size_t i = 0; i < o->n; i++) {
        o->sum[i] = sum;
        sum += o->iv[i];
        if (nulls) o->nulls[i] = none, none += o->kind[i] == 0;
    }
    o->sum[o->n] = sum;
    if (nulls) o->nulls[o->n] = none;
}

static int view(CacheSet *cs, Table *t, int col, const uint32_t *slice, size_t rows, bool sums, OrdView *out) {
    const ColIndex *ci = NULL;
    for (const ColIndex *x = __atomic_load_n(&t->colidx, __ATOMIC_ACQUIRE); x && !ci; x = x->next) {
        if (x->pos && __atomic_load_n(&x->version, __ATOMIC_ACQUIRE) == t->version && x->nrows == t->rows.len && slice >= x->pos && slice < x->pos + x->nrows)
            ci = x;
    }
    if (!ci) return -1;
    ColCache *c = cc_find(cs, col);
    if (!c) c = cc_new(cs, t, col);
    OrdCopy *o = NULL;
    int icol = 0; /* (a number for the index: its columns) */
    for (int j = 0; j < ci->nkey; j++) icol = (int)((unsigned)icol * 1009u + (unsigned)ci->key[j] + 1u);
    for (int k = 0; k < c->nord && !o; k++) {
        if (c->ord[k].icol == icol) o = &c->ord[k];
    }
    if (!o) {
        c->ord = xrealloc(c->ord, sizeof(OrdCopy) * (size_t)(c->nord + 1));
        o = &c->ord[c->nord++];
        memset(o, 0, sizeof *o);
        o->icol = icol;
    }
    if (!(o->kind && o->version == t->version && o->base == ci->pos && o->n == ci->nrows)) {
        if (!cc_pays(&o->want, &o->want_rows, t, rows)) return 0;
        bool fresh = c->n == t->rows.len;
        for (size_t b = 0; b < cc_nblocks(c->n) && fresh; b++) fresh = c->bver[b] == t->version;
        o->n = ci->nrows;
        o->base = ci->pos;
        o->kind = mem_realloc(o->kind, o->n + 1);
        o->iv = mem_realloc(o->iv, sizeof(int64_t) * (o->n + 1));
        mem_free(o->sum);
        mem_free(o->nulls);
        o->sum = NULL;
        o->nulls = NULL;
        o->summed = false;
        fill(o, t, fresh ? c : NULL, col);
        o->version = t->version;
    }
    if (sums && !o->summed) sum_up(o);
    const size_t off = (size_t)(slice - ci->pos);
    *out = (OrdView){.kind = o->kind + off, .iv = o->iv + off};
    if (o->sum) out->sum = o->sum + off;
    if (o->nulls) out->nulls = o->nulls + off;
    return 1;
}

int colcache_ordered(Table *t, int col, const uint32_t *slice, size_t rows, bool sums, OrdView *out) {
    if (t->rows.len >= CC_UNDECIDED) return -1;
    CacheSet *cs = cache_use(t);
    if (!cs) return -1;
    cache_build_lock(cs);
    const int r = view(cs, t, col, slice, rows, sums, out);
    cache_build_unlock(cs);
    return r;
}
