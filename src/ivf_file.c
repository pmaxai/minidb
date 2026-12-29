#include "ivf_file.h"

#include "bigmem.h"
#include "blob.h"
#include "ivf_file_int.h"
#include "util.h"

#include <math.h>
#include <string.h>

#define IVF_FILE_MAGIC 0x31465649u /* "IVF1" */
#define IVF_EST_MAGIC 0x32465649u  /* "IVF2" */
enum { HEAD = 32 };

uint64_t ivf_file_none(const IvfFile *f, uint64_t *zero) {
    *zero = f->nzero;
    return f->none;
}

bool ivf_encode(const Ivf *ix, BlobOut *o) {
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
    (void)ix, (void)o;
    return false;
#else
    uint64_t total = 0;
    for (int c = 0; c < ix->nlist; c++) total += ix->lists[c].n;
    const bool est = ix->est && ix->stride;
    uint32_t head[4] = {est ? IVF_EST_MAGIC : IVF_FILE_MAGIC, ix->dims, ix->l2, (uint32_t)ix->nlist};
    /* (rows of neither kind: no search uses it; the number alone says so) */
    uint64_t counts[2] = {total, ix->none.len};
    if (ix->none.len && !ix->nodd) counts[1] |= (uint64_t)(ix->nzero + 1) << 32;
    blob_put(o, head, sizeof head);
    blob_put(o, counts, sizeof counts);
    for (int c = 0; c < ix->nlist; c++) {
        float radius = nextafterf((float)ix->lists[c].radius, INFINITY);
        blob_put(o, &ix->lists[c].n, 4);
        blob_put(o, &radius, 4);
    }
    blob_put(o, ix->cent, sizeof(float) * (size_t)ix->nlist * ix->dims);
    for (int c = 0; c < ix->nlist && blob_ok(o); c++) {
        const IvfList *L = &ix->lists[c];
        for (uint32_t m = 0; m < L->n; m++) blob_put(o, &ix->ent[L->ent[m]].rowid, 8);
    }
    for (int c = 0; c < ix->nlist; c++) blob_put(o, ix->lists[c].r, sizeof(float) * ix->lists[c].n);
    if (!est) return true;
    ivf_est_put(ix, o);
    for (int c = 0; c < ix->nlist && blob_ok(o); c++) {
        const IvfList *L = &ix->lists[c];
        blob_put(o, L->bits, ix->stride * L->n);
        blob_put(o, L->bits2, ix->stride2 * L->n);
    }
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
    const bool est = h[0] == IVF_EST_MAGIC;
    if ((h[0] != IVF_FILE_MAGIC && !est) || !h[1] || !h[3] || h[3] > 1 << 20 || h[1] > 1 << 16 || counts[0] > UINT32_MAX ||
        (counts[1] && !(counts[1] >> 32))) {
        return NULL;
    }
    const uint64_t lists = 8 * (uint64_t)h[3], cent = 4 * (uint64_t)h[3] * h[1], end = HEAD + lists + cent + 12 * counts[0];
    const uint64_t more = est ? ivf_est_size((int)h[3], h[1]) + counts[0] * (bits_stride(h[1]) + bits_stride2(h[1])) : 0;
    if (len != end + more) return NULL;
    IvfFile *f = xcalloc(1, sizeof *f);
    f->root = root;
    f->dims = h[1];
    f->l2 = h[2] != 0;
    f->nlist = (int)h[3];
    f->none = (uint32_t)counts[1];
    f->nzero = counts[1] >> 32 ? (counts[1] >> 32) - 1 : 0;
    f->total = counts[0];
    f->at_cent = HEAD + lists;
    f->at_ids = HEAD + lists + cent;
    if (est) {
        f->at_est = end;
        f->at_codes = end + ivf_est_size(f->nlist, f->dims);
        f->stride = bits_stride(f->dims), f->stride2 = bits_stride2(f->dims);
    }
    f->start = xmalloc(sizeof(uint32_t) * ((size_t)h[3] + 1));
    f->radius = xmalloc(sizeof(float) * h[3]);
    char *l = xmalloc((size_t)lists);
    bool ok = blob_read(p, root, HEAD, (size_t)lists, l);
    uint64_t at = 0;
    ivf_pick();
    for (uint32_t c = 0; c < h[3] && ok; c++) {
        uint32_t n;
        memcpy(&n, l + 8 * (size_t)c, 4);
        memcpy(&f->radius[c], l + 8 * (size_t)c + 4, 4);
        f->start[c] = (uint32_t)at;
        at += n;
        ok = at <= f->total;
    }
    free(l);
    f->start[h[3]] = (uint32_t)at;
    if (ok && at == f->total) return f;
    ivf_file_free(f);
    return NULL;
}

bool ivf_file_centroids(IvfFile *f, Pager *p) {
    if (f->cent) return true;
    const size_t n = (size_t)f->nlist * f->dims;
    float *x = xmalloc(sizeof(float) * n + 1);
    if (!blob_read(p, f->root, f->at_cent, sizeof(float) * n, x)) {
        free(x);
        return false;
    }
    f->cent = x;
    f->cnorm = xmalloc(sizeof(float) * (size_t)f->nlist);
    for (int c = 0; c < f->nlist; c++) f->cnorm[c] = ivf_dotf(x + (size_t)c * f->dims, x + (size_t)c * f->dims, f->dims);
    f->flat = ivf_flat(f->l2, f->cnorm, f->nlist);
    return true;
}

void ivf_file_free(IvfFile *f) {
    if (!f) return;
    free(f->start);
    free(f->radius);
    free(f->cent);
    free(f->cnorm);
    ivf_est_free(f->est);
    free(f->from);
    free(f);
}

bool ivf_in_sorted(const int64_t *v, size_t n, int64_t x) {
    size_t lo = 0, hi = n;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (v[mid] < x) lo = mid + 1;
        else hi = mid;
    }
    return lo < n && v[lo] == x;
}

/* ---- search ---- */

void ivf_near_add(IvfNear *t, double d) {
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

float ivf_file_half(const IvfFile *f, const IvfNear *top) {
    if (top->n < top->k) return INFINITY;
    const double d = top->h[0];
    return (float)((f->l2 ? d * d / 2 : d) * (1 + 1e-6) + 1e-7);
}

double ivf_file_within(IvfFile *f, Pager *p, const float *q, uint32_t dims, double below, Arena *a, bool *most) {
    float *qn = arena_alloc_raw(a, sizeof(float) * (dims + 1));
    *most = false;
    if (dims != f->dims || !ivf_file_centroids(f, p) || !ivf_query(f->l2, q, dims, qn)) return 0;
    const double qq = ivf_dotf(qn, qn, dims), r2 = f->l2 ? below * below : 2 * below;
    double n = 0, scan = 0;
    for (int c = 0; c < f->nlist; c++) {
        const double d2 = qq + f->cnorm[c] - 2.0 * ivf_dotf(qn, f->cent + (size_t)c * dims, dims);
        const double lb = ivf_least(f->flat, d2 > 0 ? sqrt(d2) : 0, f->radius[c]);
        if (d2 < r2) n += f->start[c + 1] - f->start[c];
        if (lb * lb < r2) scan += f->start[c + 1] - f->start[c];
    }
    *most = scan > 0.9 * (double)f->total;
    return n;
}

bool ivf_file_codes2(const IvfFile *f, Pager *p, uint64_t from, const uint32_t *which, uint32_t n, uint8_t *out) {
    if (!n) return true;
    const uint32_t first = which[0], many = which[n - 1] - first + 1;
    if (n < many / 8) { /* (each is a way down the tree) */
        for (uint32_t i = 0; i < n; i++) {
            if (!blob_read(p, f->root, from + f->stride2 * (uint64_t)which[i], f->stride2, out + f->stride2 * i)) return false;
        }
        return true;
    }
    if (!blob_read(p, f->root, from + f->stride2 * (uint64_t)first, f->stride2 * many, out)) return false;
    for (uint32_t i = 0; i < n && many > n; i++) memmove(out + f->stride2 * i, out + f->stride2 * (which[i] - first), f->stride2);
    return true;
}

IvfOrder ivf_file_order(const IvfFile *f, const float *qn, double qq, int c) {
    const double d2 = qq + f->cnorm[c] - 2.0 * ivf_dotf(qn, f->cent + (size_t)c * f->dims, f->dims), e = ivf_d2_error(qq, f->cnorm[c]);
    const double dlo = d2 > e ? sqrt(d2 - e) : 0, dhi = sqrt((d2 > 0 ? d2 : 0) + e), lb = ivf_least(f->flat, dlo, f->radius[c]);
    return (IvfOrder){f->l2 ? lb : lb * lb / 2, dlo, dhi, c};
}

void ivf_file_annulus(const IvfFile *f, const IvfOrder *o, double kth, const float *r, uint32_t *m0, uint32_t *m1) {
    double lo, hi;
    ivf_annulus(f->l2, f->flat, kth, o->dlo, o->dhi, &lo, &hi);
    while (*m0 < *m1 && r[*m0] < lo) ++*m0;
    while (*m1 > *m0 && r[*m1 - 1] > hi) --*m1;
}

bool ivf_file_search(IvfFile *f, Pager *p, const float *q, uint32_t dims, size_t k, const int64_t *known,
                     size_t nknown, const double *kd, size_t nkd, const IvfRowTest *test, size_t max_rows, Arena *a,
                     IvfStats *st) {
    memset(st, 0, sizeof *st);
    st->lists = (size_t)f->nlist;
    if (f->at_est) return ivf_sure_search(f, p, q, dims, k, known, nknown, kd, nkd, test, max_rows, a, st);
    if (dims != f->dims || k == 0 || !ivf_file_centroids(f, p)) return false;
    float *qn = arena_alloc_raw(a, sizeof(float) * (dims + 1));
    if (!ivf_query(f->l2, q, dims, qn)) return false; /* every distance NULL */
    IvfNear top = {arena_alloc_raw(a, sizeof(double) * (k + 1)), 0, k};
    for (size_t i = 0; i < nkd; i++) ivf_near_add(&top, kd[i]);
    IvfOrder *ord = arena_alloc_raw(a, sizeof *ord * (size_t)f->nlist);
    double qq = ivf_dotf(qn, qn, dims);
    for (int c = 0; c < f->nlist; c++) ord[c] = ivf_file_order(f, qn, qq, c);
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
        if (top.n == k) ivf_file_annulus(f, &cur, kth, r, &m0, &m1);
        if (m0 == m1) continue;
        if (!blob_read(p, f->root, f->at_ids + 8 * ((uint64_t)s + m0), sizeof *ids * (m1 - m0), ids)) return false;
        for (uint32_t m = 0; m < m1 - m0; m++) {
            if (nknown && ivf_in_sorted(known, nknown, ids[m])) continue;
            if (++st->rows_tested > max_rows) return false;
            double d;
            bool stop = false;
            if (!test->dist(test->ud, ids[m], &d, &stop)) {
                if (stop) return false;
                continue;
            }
            if (top.n == k && d > top.h[0]) continue;
            if (test->keep(test->ud, d, &stop)) ivf_near_add(&top, d);
            if (stop) return false;
        }
    }
    return true;
}

/* ---- search by estimates (ivf_est.c, ivf_walk.c) ---- */

bool ivf_file_has_est(const IvfFile *f) { return f->at_est != 0; }

typedef struct Pick { /* a member that may be near enough */
    float est, low;
    uint32_t m;
} Pick;

static int by_est(const void *a, const void *b) {
    const float x = ((const Pick *)a)->est, y = ((const Pick *)b)->est;
    return (x > y) - (x < y);
}

typedef struct EstSearch {
    IvfFile *f;
    Pager *p;
    const float *q; /* from f->from */
    double qq, errs, errs2;
    BitQuery bits;
    IvfNear *top;
    const IvfRowTest *test;
    const int64_t *known;
    size_t nknown, max_rows, asked, kept; /* asked: whether the filter keeps them */
    IvfStats *st;
    /* room for one list */
    uint32_t cap;
    uint8_t *codes;
    int64_t *ids;
    uint32_t *pick;
    float *est, *low, *cent;
    Pick *picks;
} EstSearch;

static void list_room(EstSearch *s, uint32_t n, Arena *a) {
    if (n <= s->cap) return;
    s->cap = n + n / 2;
    s->codes = arena_alloc_raw(a, (s->f->stride + s->f->stride2) * s->cap + 1);
    s->ids = arena_alloc_raw(a, sizeof *s->ids * s->cap);
    s->pick = arena_alloc_raw(a, sizeof *s->pick * s->cap);
    s->est = arena_alloc_raw(a, sizeof *s->est * s->cap);
    s->low = arena_alloc_raw(a, sizeof *s->low * s->cap);
    s->picks = arena_alloc_raw(a, sizeof *s->picks * s->cap);
}

/* The rows of list c that can be among the k nearest, the most promising
 * first. */
static bool est_list(EstSearch *s, int c, Arena *a) {
    IvfFile *f = s->f;
    const uint32_t at = f->start[c], n = f->start[c + 1] - at;
    if (!n) return true;
    list_room(s, n, a);
    if (!blob_read(s->p, f->root, f->at_cent + sizeof(float) * (uint64_t)c * f->dims, sizeof(float) * f->dims, s->cent) ||
        !blob_read(s->p, f->root, f->at_codes + (f->stride + f->stride2) * (uint64_t)at, f->stride * n, s->codes)) {
        return false;
    }
    ivf_minus(s->cent, f->from, f->dims);
    const double p = ivf_dotf(s->q, s->cent, f->dims), cc = ivf_dotf(s->cent, s->cent, f->dims);
    const double d2 = s->qq + cc - 2 * p > 0 ? s->qq + cc - 2 * p : 0;
    const float more = (float)(ivf_d2_error(s->qq, cc) + 2e-7), base = (float)(s->qq / 2 - p);
    const float slack2 = (float)(s->errs2 * sqrt(d2 + s->bits.round2));
    float lim = ivf_file_half(f, s->top) + more;
    const uint32_t some = bits_scan(&s->bits, s->codes, n, base, (float)(s->errs * sqrt(d2 + s->bits.round)), lim, s->pick, s->est, s->low);
    uint8_t *codes2 = s->codes + n * f->stride;
    if (!ivf_file_codes2(f, s->p, f->at_codes + (f->stride + f->stride2) * (uint64_t)at + f->stride * (uint64_t)n, s->pick, some, codes2)) return false;
    uint32_t np = 0;
    for (uint32_t i = 0; i < some; i++) {
        const uint32_t m = s->pick[i];
        float err, d = bits_refine(&s->bits, s->codes + m * f->stride, codes2 + i * f->stride2, base, &err);
        if (d - slack2 * err <= lim) s->picks[np++] = (Pick){d, d - slack2 * err, m};
    }
    if (!np) return true;
    qsort(s->picks, np, sizeof *s->picks, by_est);
    if (!blob_read(s->p, f->root, f->at_ids + 8 * (uint64_t)at, sizeof *s->ids * n, s->ids)) return false;
    for (uint32_t i = 0; i < np; i++) {
        if (s->picks[i].low > lim) continue;
        const int64_t id = s->ids[s->picks[i].m];
        if (s->nknown && ivf_in_sorted(s->known, s->nknown, id)) continue;
        if (++s->st->rows_tested > s->max_rows) return false;
        double d;
        bool stop = false;
        if (!s->test->dist(s->test->ud, id, &d, &stop)) {
            if (stop) return false;
            continue;
        }
        if (s->top->n == s->top->k && d > s->top->h[0]) continue;
        s->asked++;
        /* (a filter that keeps too few: known after some rows) */
        if (s->asked % 64 == 0 && (s->top->k - s->top->n) * (s->asked + 1) > (s->kept + 1) * s->max_rows) return false;
        if (s->test->keep(s->test->ud, d, &stop)) ivf_near_add(s->top, d), s->kept++;
        if (stop) return false;
        lim = ivf_file_half(f, s->top) + more;
    }
    return true;
}

bool ivf_file_est_search(IvfFile *f, Pager *p, const float *q, uint32_t dims, size_t k, const int64_t *known,
                         size_t nknown, const double *kd, size_t nkd, const IvfRowTest *test, size_t max_rows,
                         const IvfMode *mode, Arena *a, IvfStats *st) {
    memset(st, 0, sizeof *st);
    st->lists = (size_t)f->nlist;
    st->miss = mode->miss * (double)k;
    if (dims != f->dims || k == 0 || !f->at_est) return false;
    if (!f->est) {
        free(f->from);
        f->from = NULL;
        f->est = ivf_est_get(p, f->root, f->at_est, f->nlist, f->dims, false, &f->from);
    }
    if (!f->est) return false;
    float *qn = arena_alloc_raw(a, sizeof(float) * (dims + 1));
    if (!ivf_query(f->l2, q, dims, qn)) return false; /* every distance NULL */
    ivf_minus(qn, f->from, dims);
    IvfNear top = {arena_alloc_raw(a, sizeof(double) * (k + 1)), 0, k};
    for (size_t i = 0; i < nkd; i++) ivf_near_add(&top, kd[i]);
    IvfEstQuery e;
    EstSearch s = {.f = f, .p = p, .q = qn, .qq = ivf_dotf(qn, qn, dims), .top = &top, .test = test, .known = known,
                   .nknown = nknown, .max_rows = max_rows, .st = st, .cent = arena_alloc_raw(a, sizeof(float) * (dims + 1))};
    ivf_est_begin(&e, f->est, qn, s.qq, k, mode, a, NULL, NULL, 0);
    s.errs = ivf_est_errors(&e, &s.errs2);
    bits_query(&s.bits, qn, dims, a);
    const double from2 = f->l2 ? ivf_dotf(f->from, f->from, dims) : 0;
    for (size_t look = 1;;) {
        if (top.n == k && st->lists_scanned >= look) {
            e.kept = (double)(s.kept + 1) / (double)(s.asked + 1); /* (of the rows near enough to be asked) */
            const double D = f->l2 ? top.h[0] * top.h[0] : 2 * top.h[0];
            if (ivf_est_enough(&e, D)) return !f->l2 || !ivf_est_blurred(f->est, from2, s.qq, D);
            look = st->lists_scanned + 1 + st->lists_scanned / 8;
        }
        const int c = ivf_est_next(&e);
        if (c < 0) return true;
        st->lists_scanned++;
        if (!est_list(&s, c, a)) return false;
    }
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

Ivf *ivf_file_load(IvfFile *f, Pager *p, const Table *t, int col, const int64_t *changed, size_t nchanged,
                   bool codes) {
    size_t n = t->rows.len, dims = f->dims;
    if (!n || n > UINT32_MAX || t->cols[col].vec_dims != (int)dims) return NULL;
    int64_t *ids = mem_alloc(sizeof *ids * (f->total + 1));
    float *r = mem_alloc(sizeof *r * (f->total + 1));
    bool ok = blob_read(p, f->root, f->at_ids, sizeof *ids * f->total, ids) &&
              blob_read(p, f->root, f->at_ids + 8 * f->total, sizeof *r * f->total, r) && ivf_file_centroids(f, p);
    Ivf *ix = NULL;
    if (ok) {
        ix = ivf_shell(f->dims, f->l2, f->nlist, f->cent);
        ivf_entries(ix, t);
        ix->made_rows = f->total;
        if (codes && n >= IVF_EST_ROWS) ix->stride = bits_stride(f->dims), ix->stride2 = bits_stride2(f->dims);
        double far = 0; /* (for placing the rows that came since: ivf.c assign_run) */
        for (int c = 0; c < f->nlist; c++) {
            for (uint32_t m = f->start[c]; m < f->start[c + 1]; m++) {
                far += (double)r[m] * r[m];
                if (nchanged && ivf_in_sorted(changed, nchanged, ids[m])) continue;
                size_t i = row_position(t, ids[m]);
                if (i == SIZE_MAX) continue;
                ix->ent[i].list = (uint32_t)c;
                ix->ent[i].r = r[m];
            }
        }
        if (f->total) ix->typ2 = (float)(far / (double)f->total);
        uint32_t *todo = xmalloc(sizeof *todo * (n + 1));
        size_t ntodo = 0;
        for (size_t i = 0; i < n; i++) {
            if (ix->ent[i].list == UINT32_MAX) todo[ntodo++] = (uint32_t)i;
        }
        ivf_place(ix, t, col, todo, ntodo, NULL);
        free(todo);
        for (int c = 0; c < f->nlist; c++) { /* (placing raises a radius for the new members only) */
            ivf_raise(ix, (uint32_t)c, f->radius[c]);
        }
        ivf_groups_make(ix); /* (not in the file: made again, after the lists as in ivf_build) */
    }
    mem_free(ids);
    mem_free(r);
    return ix;
}
