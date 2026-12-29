/* Method ivf_est's statistics in the database file (see ivf_est.h). */
#include "ivf_est.h"

#include <stdlib.h>
#include <string.h>

#include "util.h"

/* The numbers of a build that the arrays depend on: another build's data
 * is not read. */
typedef struct Head {
    uint32_t nlist, dims, ns, nears, tail, kin_u, kin_z, nstat;
    float off, off2;
    uint32_t zero[6];
} Head;

typedef struct Part {
    size_t size;
    void *at;
} Part;

enum { PARTS = 6, UPKEEP = 2 };

/* The plain arrays, in their order; the last UPKEEP ones are for the
 * upkeep in memory only. */
static void parts(IvfEst *e, Part p[PARTS + UPKEEP]) {
    const size_t f = sizeof(float), w = f * (size_t)est_padded(e->nlist), ns = f * SPREAD_ROWS;
    const Part all[PARTS + UPKEEP] = {{w, e->mm},       {NSTAT * w, e->stat},          {ns, e->norm2}, {ns, e->list},
                                      {sizeof e->tail, e->tail}, {sizeof e->kin, e->kin},
                                      {f * (size_t)e->nlist * e->dims, e->mean}, {w, e->apart}};
    memcpy(p, all, sizeof all);
}

/* Bytes before those for the upkeep. */
static size_t search_size(int nlist, uint32_t dims) {
    IvfEst e = {.nlist = nlist, .dims = dims};
    Part p[PARTS + UPKEEP];
    parts(&e, p);
    size_t n = sizeof(Head) + sizeof(float) * dims + ivf_bytes_size(nlist, dims) + ivf_bytes_size(SPREAD_ROWS, dims);
    for (int i = 0; i < PARTS; i++) n += p[i].size;
    return n;
}

size_t ivf_est_size(int nlist, uint32_t dims) {
    IvfEst e = {.nlist = nlist, .dims = dims};
    Part p[PARTS + UPKEEP];
    parts(&e, p);
    return search_size(nlist, dims) + p[PARTS].size + p[PARTS + 1].size;
}

void ivf_est_put(const Ivf *ix, BlobOut *o) {
    IvfEst *e = ix->est;
    const Head h = {(uint32_t)e->nlist, e->dims, (uint32_t)e->ns, NEARS, IVF_TAIL, KIN_U, KIN_Z, NSTAT, e->off, e->off2, {0}};
    blob_put(o, &h, sizeof h);
    blob_put(o, ix->from, sizeof(float) * e->dims);
    IvfBytes *mean = e->mean8 ? e->mean8 : ivf_bytes_make(e->mean, e->nlist, e->dims, true);
    ivf_bytes_put(mean, o);
    if (mean != e->mean8) ivf_bytes_free(mean);
    /* (always SPREAD_ROWS of the sample, though fewer may count) */
    IvfBytes *vec = e->vec8 ? e->vec8 : ivf_bytes_make(e->vec, SPREAD_ROWS, e->dims, true);
    ivf_bytes_put(vec, o);
    if (vec != e->vec8) ivf_bytes_free(vec);
    Part p[PARTS + UPKEEP];
    parts(e, p);
    for (int i = 0; i < PARTS + UPKEEP; i++) {
        blob_put(o, p[i].at, p[i].size);
    }
}

float *ivf_est_from(Pager *p, PageNo root, uint64_t at, uint32_t dims) {
    Head h;
    float *from = xmalloc(sizeof(float) * dims + 1);
    if (blob_read(p, root, at, sizeof h, &h) && h.dims == dims && blob_read(p, root, at + sizeof h, sizeof(float) * dims, from)) return from;
    free(from);
    return NULL;
}

IvfEst *ivf_est_get(Pager *p, PageNo root, uint64_t at, int nlist, uint32_t dims, bool whole, float **from) {
    Head h;
    if (!blob_read(p, root, at, sizeof h, &h) || h.nlist != (uint32_t)nlist || h.dims != dims || h.ns > SPREAD_ROWS || !h.ns ||
        h.nears != NEARS || h.tail != IVF_TAIL || h.kin_u != KIN_U || h.kin_z != KIN_Z || h.nstat != NSTAT) {
        return NULL;
    }
    IvfEst *e = xcalloc(1, sizeof *e);
    const size_t w = (size_t)est_padded(nlist), f = sizeof(float) * dims;
    *e = (IvfEst){.nlist = nlist, .dims = dims, .ns = (int)h.ns, .off = h.off, .off2 = h.off2};
    e->mm = xmalloc(sizeof(float) * w);
    e->stat = xmalloc(sizeof(float) * NSTAT * w);
    e->norm2 = xmalloc(sizeof(float) * SPREAD_ROWS);
    e->list = xmalloc(sizeof(uint32_t) * SPREAD_ROWS);
    if (whole) e->mean = xmalloc(f * (size_t)nlist + 1), e->apart = xmalloc(sizeof(float) * w);
    *from = xmalloc(f + 1);
    at += sizeof h;
    bool ok = blob_read(p, root, at, f, *from);
    at += f;
    e->mean8 = ok ? ivf_bytes_get(p, root, at, nlist, dims) : NULL;
    at += ivf_bytes_size(nlist, dims);
    e->vec8 = e->mean8 ? ivf_bytes_get(p, root, at, SPREAD_ROWS, dims) : NULL;
    at += ivf_bytes_size(SPREAD_ROWS, dims);
    ok = e->vec8 != NULL;
    Part all[PARTS + UPKEEP];
    parts(e, all);
    for (int i = 0; i < (whole ? PARTS + UPKEEP : PARTS) && ok; i++) {
        ok = blob_read(p, root, at, all[i].size, all[i].at);
        at += all[i].size;
    }
    for (int i = 0; i < e->ns && ok; i++) ok = e->list[i] < h.nlist;
    if (ok) return e;
    ivf_est_free(e);
    free(*from);
    *from = NULL;
    return NULL;
}
