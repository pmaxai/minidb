#include "filenear.h"

#include "btree.h"
#include "codec.h"
#include "cold.h"
#include "cold_int.h"
#include "distance.h"
#include "threads.h"
#include "util.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

enum { PART_NUMBERS = 1 << 20 }; /* (fewer are not worth a thread) */

typedef struct Part {
    Pager *p;
    const Table *t;
    int col;
    bool l2, ok;
    const float *q;
    uint32_t dims;
    uint64_t from, n;
    size_t k, most, none, nzero;
    double bound; /* none farther is wanted */
    VEC(FileNear) near;
    float *x;     /* one vector, aligned */
    THREADS_APART;
} Part;

static int by_distance(const void *a, const void *b) {
    const FileNear *x = a, *y = b;
    return x->d != y->d ? (x->d > y->d) - (x->d < y->d) : (x->id > y->id) - (x->id < y->id);
}

/* Only those as near as the k-th stay (all that are equal to it, too). */
static size_t nearest(FileNear *v, size_t n, size_t k) {
    if (n) qsort(v, n, sizeof *v, by_distance);
    while (k && n > k && v[n - 1].d > v[k - 1].d) n--;
    return n;
}

static bool part_row(void *ud, int64_t rowid, const uint8_t *data, uint32_t len) {
    Part *p = ud;
    Dec dec = {data, data + len, true};
    for (int c = 0; c < p->col && dec.p < dec.end; c++) dec_pass(&dec);
    if (dec.p == dec.end) { /* (the row is older than the column) */
        p->none++;
        return dec.ok && !p->t->cols[p->col].fill;
    }
    const uint8_t tag = *dec.p;
    uint32_t n = 0;
    const uint8_t *v = dec_vector_at(&dec, &n);
    if (!v || !dec.ok) {
        p->none++;
        return dec.ok && tag == TAG_NULL;
    }
    if (n != p->dims) return false;
    const float *x = (const float *)(const void *)v;
    if ((uintptr_t)v & 3) x = memcpy(p->x, v, sizeof(float) * n);
    double d;
    if (p->l2) {
        d = distance_l2(x, p->q, n);
    } else if (!distance_cosine(x, p->q, n, &d)) {
        p->none++, p->nzero++;
        return true;
    }
    if (!(d <= p->bound)) return !isnan(d);
    vec_push(&p->near, ((FileNear){d, rowid}));
    if (p->k && p->near.len >= 4 * p->k + 1024 && p->near.len >= 2 * p->most) return false; /* (as many are equally far) */
    if (p->k && p->near.len % (2 * p->k + 512) == 0) {
        p->near.len = nearest(p->near.items, p->near.len, p->k);
        if (p->near.len >= p->k) p->bound = p->near.items[p->k - 1].d;
    }
    return p->k || p->near.len <= p->most;
}

static void *part_run(void *job) {
    Part *p = job;
    p->ok = bt_slice(p->p, p->t->root, p->from, p->n, part_row, p);
    if (p->ok) p->near.len = nearest(p->near.items, p->near.len, p->k);
    return NULL;
}

void file_nears_free(FileNears *f) {
    if (!f) return;
    free(f->at);
    free(f->q);
    free(f);
}

static bool same_search(const FileNears *f, const FileNears *w) {
    return f && f->gen == w->gen && f->root == w->root && f->dims == w->dims && f->col == w->col && f->l2 == w->l2 && memcmp(f->q, w->q, sizeof(float) * w->dims) == 0 &&
           (f->all ? !(f->below < w->below) : w->k ? w->k <= f->k : f->n && w->below < f->at[f->n - 1].d);
}

const FileNears *file_nears(Db *db, Table *t, int col, bool l2, const float *q, uint32_t dims, size_t least, size_t k, double below, size_t most, Arena *a) {
    FileNears want = {.gen = t->root_gen, .root = t->root, .dims = dims, .col = col, .l2 = l2, .q = (float *)q, .k = least, .below = below};
    if (same_search(db->nears, &want)) return db->nears;
    want.k = k;
    if (!cold_stream_pays(db, t)) return NULL;
    const uint64_t rows = t->root_rows, worth = rows * dims / PART_NUMBERS;
    const int cores = threads_alone ? 1 : threads_max(), jobs = worth < 1 ? 1 : worth < (uint64_t)cores ? (int)worth : cores;
    Part *part = arena_alloc(a, sizeof *part * (size_t)jobs);
    distance_method(); /* (chosen before the threads start) */
    for (int j = 0; j < jobs; j++) {
        const uint64_t from = rows * (uint64_t)j / (uint64_t)jobs;
        part[j] = (Part){.p = db->pager, .t = t, .col = col, .l2 = l2, .q = q, .dims = dims, .from = from, .n = rows * (uint64_t)(j + 1) / (uint64_t)jobs - from,
                         .k = k, .most = most, .bound = below, .x = arena_alloc_raw(a, sizeof(float) * (dims + 1))};
    }
    threads_run(part, sizeof *part, jobs, part_run);
    bool ok = true;
    size_t n = 0;
    for (int j = 0; j < jobs; j++) ok = ok && part[j].ok, n += part[j].near.len;
    FileNears *f = xmalloc(sizeof *f);
    *f = want;
    f->q = xmalloc(sizeof(float) * dims + 1);
    memcpy(f->q, q, sizeof(float) * dims);
    f->at = xmalloc(sizeof *f->at * (n + 1));
    for (int j = 0; j < jobs; j++) {
        if (part[j].near.len) memcpy(f->at + f->n, part[j].near.items, sizeof *f->at * part[j].near.len);
        f->n += part[j].near.len;
        f->none += part[j].none, f->nzero += part[j].nzero;
        vec_free(&part[j].near);
    }
    f->n = nearest(f->at, f->n, k);
    f->all = !k || f->n + f->none == rows;
    file_nears_free(db->nears);
    db->nears = NULL;
    if (ok && f->n <= most) return db->nears = f;
    file_nears_free(f);
    return NULL;
}
