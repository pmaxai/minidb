#include "ivf_file.h"

#include "bigmem.h"
#include "blob.h"
#include "ivf_int.h"
#include "util.h"

#include <math.h>
#include <string.h>

#define IVF_FILE_MAGIC 0x31465649u /* "IVF1" */
enum { HEAD = 32 };

struct IvfFile {
    PageNo root;
    uint32_t dims;
    bool l2;
    int nlist;
    uint64_t total;   /* members */
    uint64_t at_ids;  /* where the rowids start */
    uint32_t *start;  /* nlist + 1: each list's first member */
    float *radius;
    float *cent, *cnorm;
};

bool ivf_encode(const Ivf *ix, StrBuf *sb) {
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
    (void)ix, (void)sb;
    return false;
#else
    uint64_t total = 0;
    for (int c = 0; c < ix->nlist; c++) total += ix->lists[c].n;
    size_t dims = ix->dims, cent = sizeof(float) * (size_t)ix->nlist * dims;
    sb_reserve(sb, HEAD + 8 * (size_t)ix->nlist + cent + 12 * total + 1);
    char *p = sb->buf + sb->len;
    uint32_t head[4] = {IVF_FILE_MAGIC, ix->dims, ix->l2, (uint32_t)ix->nlist};
    uint64_t counts[2] = {total, ix->nbad};
    memcpy(p, head, 16);
    memcpy(p + 16, counts, 16);
    p += HEAD;
    for (int c = 0; c < ix->nlist; c++, p += 8) {
        float radius = nextafterf((float)ix->lists[c].radius, INFINITY);
        memcpy(p, &ix->lists[c].n, 4);
        memcpy(p + 4, &radius, 4);
    }
    memcpy(p, ix->cent, cent);
    p += cent;
    for (int c = 0; c < ix->nlist; c++) {
        const IvfList *L = &ix->lists[c];
        for (uint32_t m = 0; m < L->n; m++, p += 8) memcpy(p, &ix->ent[L->ent[m]].rowid, 8);
    }
    for (int c = 0; c < ix->nlist; c++) {
        const IvfList *L = &ix->lists[c];
        if (L->n) memcpy(p, L->r, sizeof(float) * L->n);
        p += sizeof(float) * L->n;
    }
    sb->len = (size_t)(p - sb->buf);
    sb->buf[sb->len] = 0;
    return true;
#endif
}

IvfFile *ivf_file_open(Pager *p, PageNo root, uint64_t len) {
    char head[HEAD];
    uint32_t h[4];
    uint64_t counts[2];
    if (len < HEAD || !blob_read(p, root, 0, HEAD, head)) return NULL;
    memcpy(h, head, 16);
    memcpy(counts, head + 16, 16);
    uint64_t lists = 8 * (uint64_t)h[3], cent = 4 * (uint64_t)h[3] * h[1];
    if (h[0] != IVF_FILE_MAGIC || !h[1] || !h[3] || h[3] > 1 << 20 || h[1] > 1 << 16 || counts[1] ||
        counts[0] > UINT32_MAX || len != HEAD + lists + cent + 12 * counts[0]) {
        return NULL; /* (rows without a usable vector: their NULL distance sorts first) */
    }
    IvfFile *f = xcalloc(1, sizeof *f);
    f->root = root;
    f->dims = h[1];
    f->l2 = h[2] != 0;
    f->nlist = (int)h[3];
    f->total = counts[0];
    f->at_ids = HEAD + lists + cent;
    f->start = xmalloc(sizeof(uint32_t) * ((size_t)h[3] + 1));
    f->radius = xmalloc(sizeof(float) * h[3]);
    f->cent = xmalloc((size_t)cent + 1);
    f->cnorm = xmalloc(sizeof(float) * h[3]);
    char *l = xmalloc((size_t)lists);
    bool ok = blob_read(p, root, HEAD, (size_t)lists, l) && blob_read(p, root, HEAD + lists, (size_t)cent, f->cent);
    uint64_t at = 0;
    ivf_pick();
    for (uint32_t c = 0; c < h[3] && ok; c++) {
        uint32_t n;
        memcpy(&n, l + 8 * (size_t)c, 4);
        memcpy(&f->radius[c], l + 8 * (size_t)c + 4, 4);
        f->start[c] = (uint32_t)at;
        at += n;
        const float *x = f->cent + (size_t)c * f->dims;
        f->cnorm[c] = ivf_dotf(x, x, f->dims);
        ok = at <= f->total;
    }
    free(l);
    f->start[h[3]] = (uint32_t)at;
    if (ok && at == f->total) return f;
    ivf_file_free(f);
    return NULL;
}

void ivf_file_free(IvfFile *f) {
    if (!f) return;
    free(f->start);
    free(f->radius);
    free(f->cent);
    free(f->cnorm);
    free(f);
}

static bool in_sorted(const int64_t *v, size_t n, int64_t x) {
    size_t lo = 0, hi = n;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (v[mid] < x) lo = mid + 1;
        else hi = mid;
    }
    return lo < n && v[lo] == x;
}

/* ---- search ---- */

typedef struct Near { /* the k smallest distances: a max-heap once full */
    double *h;
    size_t n, k;
} Near;

static void near_add(Near *t, double d) {
    if (t->n < t->k) {
        t->h[t->n++] = d;
        if (t->n == t->k) {
            for (size_t i = t->k / 2; i-- > 0;) ivf_heap_down(t->h, t->k, i);
        }
    } else if (d < t->h[0]) {
        t->h[0] = d;
        ivf_heap_down(t->h, t->k, 0);
    }
}

bool ivf_file_search(const IvfFile *f, Pager *p, const float *q, uint32_t dims, size_t k, const int64_t *known,
                     size_t nknown, const double *kd, size_t nkd, const IvfRowTest *test, size_t max_rows, Arena *a,
                     IvfStats *st) {
    memset(st, 0, sizeof *st);
    st->lists = (size_t)f->nlist;
    if (dims != f->dims || k == 0) return false;
    float *qn = arena_alloc_raw(a, sizeof(float) * (dims + 1));
    if (!ivf_query(f->l2, q, dims, qn)) return false; /* every distance NULL */
    Near top = {arena_alloc_raw(a, sizeof(double) * (k + 1)), 0, k};
    for (size_t i = 0; i < nkd; i++) near_add(&top, kd[i]);
    /* the same bounds as ivf_search (ivf_search.c), with its slack */
    IvfOrder *ord = arena_alloc_raw(a, sizeof *ord * (size_t)f->nlist);
    double qq = ivf_dotf(qn, qn, dims);
    for (int c = 0; c < f->nlist; c++) {
        double d2 = qq + f->cnorm[c] - 2.0 * ivf_dotf(qn, f->cent + (size_t)c * dims, dims);
        double e = ivf_d2_error(qq, f->cnorm[c]);
        double dlo = d2 > e ? sqrt(d2 - e) : 0, dhi = sqrt((d2 > 0 ? d2 : 0) + e), lb = dlo - f->radius[c] * (1 + 1e-6) - 1e-4;
        if (lb < 0) lb = 0;
        ord[c] = (IvfOrder){f->l2 ? lb : lb * lb / 2, dlo, dhi, c};
    }
    int nord = f->nlist;
    ivf_ord_heapify(ord, nord);
    uint32_t cap = 0;
    int64_t *ids = NULL;
    float *r = NULL;
    while (nord > 0) {
        double kth = top.n == k ? top.h[0] : INFINITY;
        if (ord[0].lb > kth + 1e-6 + 1e-6 * kth) return true;
        IvfOrder cur = ivf_ord_pop(ord, &nord);
        uint32_t s = f->start[cur.list], n = f->start[cur.list + 1] - s;
        st->lists_scanned++;
        if (!n) continue;
        if (n > cap) {
            cap = n + n / 2;
            ids = arena_alloc_raw(a, sizeof *ids * cap);
            r = arena_alloc_raw(a, sizeof *r * cap);
        }
        if (!blob_read(p, f->root, f->at_ids + 8 * f->total + 4 * (uint64_t)s, sizeof *r * n, r)) return false;
        uint32_t m0 = 0, m1 = n;
        if (top.n == k) {
            double kl2 = ivf_reach(f->l2, kth, cur.dhi);
            while (m0 < m1 && r[m0] < cur.dlo - kl2) m0++;
            while (m1 > m0 && r[m1 - 1] > cur.dhi + kl2) m1--;
        }
        if (m0 == m1) continue;
        if (!blob_read(p, f->root, f->at_ids + 8 * ((uint64_t)s + m0), sizeof *ids * (m1 - m0), ids)) return false;
        for (uint32_t m = 0; m < m1 - m0; m++) {
            if (nknown && in_sorted(known, nknown, ids[m])) continue;
            if (++st->rows_tested > max_rows) return false;
            double d;
            bool stop = false;
            if (!test->dist(test->ud, ids[m], &d, &stop)) {
                if (stop) return false;
                continue;
            }
            if (top.n == k && d > top.h[0]) continue;
            if (test->keep(test->ud, d, &stop)) near_add(&top, d);
            if (stop) return false;
        }
    }
    return true;
}

/* ---- into memory ---- */

/* The position of rowid in t (rows in rowid order), SIZE_MAX if none. */
static size_t row_position(const Table *t, int64_t rowid) {
    size_t n = t->rows.len, lo = 0, hi = n;
    if (!n) return SIZE_MAX;
    uint64_t g = (uint64_t)rowid - (uint64_t)t->rows.items[0]->rowid; /* (dense rowids: one probe) */
    if (g < n && t->rows.items[g]->rowid == rowid) return g;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (t->rows.items[mid]->rowid < rowid) lo = mid + 1;
        else hi = mid;
    }
    return lo < n && t->rows.items[lo]->rowid == rowid ? lo : SIZE_MAX;
}

Ivf *ivf_file_load(const IvfFile *f, Pager *p, const Table *t, int col, const int64_t *changed, size_t nchanged,
                   bool codes) {
    size_t n = t->rows.len, dims = f->dims;
    if (!n || n > UINT32_MAX || t->cols[col].vec_dims != (int)dims) return NULL;
    int64_t *ids = mem_alloc(sizeof *ids * (f->total + 1));
    float *r = mem_alloc(sizeof *r * (f->total + 1));
    bool ok = blob_read(p, f->root, f->at_ids, sizeof *ids * f->total, ids) &&
              blob_read(p, f->root, f->at_ids + 8 * f->total, sizeof *r * f->total, r);
    Ivf *ix = NULL;
    if (ok) {
        ix = ivf_shell(f->dims, f->l2, f->nlist, f->cent);
        ix->ent = mem_alloc(sizeof(IvfEntry) * (n + 1));
        ix->nent = ix->nrows = n;
        ix->version = t->version;
        if (codes && n >= IVF_EST_ROWS) ix->stride = bits_stride(f->dims), ix->stride2 = bits_stride2(f->dims);
        for (size_t i = 0; i < n; i++) {
            if (i + 16 < n) __builtin_prefetch(t->rows.items[i + 16], 1);
            Row *row = t->rows.items[i];
            row_ref(row);
            ix->ent[i] = (IvfEntry){row->rowid, row, (uint32_t)i, UINT32_MAX, 0};
        }
        for (int c = 0; c < f->nlist; c++) {
            for (uint32_t m = f->start[c]; m < f->start[c + 1]; m++) {
                if (nchanged && in_sorted(changed, nchanged, ids[m])) continue;
                size_t i = row_position(t, ids[m]);
                if (i == SIZE_MAX) continue;
                ix->ent[i].list = (uint32_t)c;
                ix->ent[i].r = r[m];
            }
        }
        uint32_t *todo = xmalloc(sizeof *todo * (n + 1));
        size_t ntodo = 0;
        for (size_t i = 0; i < n; i++) {
            if (ix->ent[i].list == UINT32_MAX) todo[ntodo++] = (uint32_t)i;
        }
        ivf_place(ix, t, col, todo, ntodo, NULL);
        free(todo);
        for (int c = 0; c < f->nlist; c++) { /* (placing raises a radius for the new members only) */
            if (f->radius[c] > ix->lists[c].radius) ix->lists[c].radius = f->radius[c];
        }
    }
    mem_free(ids);
    mem_free(r);
    return ix;
}
