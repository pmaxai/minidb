/* The exact searches in a stored index that has the rows' short codes: what
 * they say for certain (ivf_sure.h) leaves few rows to look up, also where
 * the lists' radii exclude next to nothing (200,000 chunks of 256 numbers,
 * whose clusters overlap: all 513 lists may hold one of the 10 nearest, and
 * 300 rows are looked up). */
#include "ivf_file_int.h"
#include "ivf_sure.h"

#include <math.h>
#include <string.h>

typedef struct Found { /* a row that may be near enough */
    float est, low;
    int64_t id;
} Found;

/* The codes of the lists' members, and those of them that are left. */
typedef struct Sure {
    IvfFile *f;
    Pager *p;
    Arena *a;
    SureQuery q;
    const float *qn, *at; /* the query, and measured from f->from */
    double qq;
    float *cent, *est, *low, *high, *r;
    uint8_t *codes, *codes2;
    int64_t *ids;
    uint32_t *some;       /* the members left: their est, low, high are in their order */
    uint32_t cap, lists;  /* room for so many members; lists seen */
    double left;          /* the share of the last ones' members that the first codes did not exclude */
    VEC(Found) found;
    size_t sorted;        /* the first ones of them that are in order */
} Sure;

static bool sure_begin(Sure *s, IvfFile *f, Pager *p, const float *q, uint32_t dims, Arena *a) {
    *s = (Sure){.f = f, .p = p, .a = a};
    if (!f->at_est || dims != f->dims || !ivf_file_centroids(f, p)) return false;
    if (!f->from) f->from = ivf_est_from(p, f->root, f->at_est, dims);
    float *qn = arena_alloc_raw(a, sizeof(float) * (dims + 1)), *at = arena_alloc_raw(a, sizeof(float) * (dims + 1));
    if (!f->from || !ivf_query(f->l2, q, dims, qn)) return false; /* (or every distance is NULL) */
    memcpy(at, qn, sizeof(float) * dims);
    ivf_minus(at, f->from, dims);
    s->qn = qn, s->at = at;
    s->qq = ivf_dotf(qn, qn, dims);
    s->cent = arena_alloc_raw(a, sizeof(float) * (dims + 1));
    sure_query(&s->q, at, dims, a);
    return true;
}

static void room(Sure *s, uint32_t n) {
    if (n <= s->cap) return;
    const uint32_t cap = s->cap = n + n / 2;
    s->codes = arena_alloc_raw(s->a, s->f->stride * cap + 1);
    s->codes2 = arena_alloc_raw(s->a, s->f->stride2 * cap + 1);
    s->ids = arena_alloc_raw(s->a, sizeof *s->ids * cap);
    s->some = arena_alloc_raw(s->a, sizeof *s->some * (cap + 1));
    float **all[] = {&s->est, &s->low, &s->high, &s->r};
    for (int i = 0; i < 4; i++) *all[i] = arena_alloc_raw(s->a, sizeof(float) * cap);
}

/* The members of the list o that can be within the distance kth (half its
 * square: lim), their rowids too: how many; -1: they cannot be read. */
static int list_left(Sure *s, const IvfOrder *o, double kth, float lim) {
    IvfFile *f = s->f;
    const uint32_t at = f->start[o->list], all = f->start[o->list + 1] - at;
    if (!all) return 0;
    room(s, all);
    if (!blob_read(s->p, f->root, f->at_ids + 8 * f->total + 4 * (uint64_t)at, sizeof *s->r * all, s->r)) return -1;
    uint32_t m0 = 0, m1 = all;
    if (isfinite(kth)) ivf_file_annulus(f, o, kth, s->r, &m0, &m1);
    const uint32_t n = m1 - m0;
    if (!n) return 0;
    const uint64_t from = f->at_codes + (f->stride + f->stride2) * (uint64_t)at;
    if (!blob_read(s->p, f->root, from + f->stride * (uint64_t)m0, f->stride * n, s->codes)) return -1;
    memcpy(s->cent, f->cent + (size_t)o->list * f->dims, sizeof(float) * f->dims);
    ivf_minus(s->cent, f->from, f->dims);
    const double dot = ivf_dotf(s->at, s->cent, f->dims), mm = ivf_dotf(s->cent, s->cent, f->dims), w2 = s->q.qq + mm - 2 * dot, base = s->q.qq / 2 - dot;
    /* (where the first codes left most rows of the last lists, they are not asked but now and then) */
    const bool first = isfinite(lim) && (s->left < 0.5 || s->lists % 8 == 0);
    if (first) sure_rows(&s->q, s->codes, NULL, s->r + m0, n, base, w2, mm, s->est, s->low, NULL);
    uint32_t some = 0, np = 0;
    for (uint32_t i = 0; i < n; i++) {
        s->some[some] = i;
        some += !first || s->low[i] <= lim;
    }
    if (first) s->left = (s->left + (double)some / n) / 2;
    s->lists++;
    if (!ivf_file_codes2(f, s->p, from + f->stride * (uint64_t)all + f->stride2 * (uint64_t)m0, s->some, some, s->codes2)) return -1;
    for (uint32_t i = 0; i < some; i++) {
        if (s->some[i] != i) memcpy(s->codes + f->stride * i, s->codes + f->stride * s->some[i], f->stride);
        s->r[i] = s->r[m0 + s->some[i]];
    }
    sure_rows(&s->q, s->codes, s->codes2, s->r, some, base, w2, mm, s->est, s->low, s->high);
    for (uint32_t i = 0; i < some; i++) {
        s->est[np] = s->est[i], s->low[np] = s->low[i], s->high[np] = s->high[i], s->some[np] = s->some[i];
        np += s->low[i] <= lim;
    }
    if (np && !blob_read(s->p, f->root, f->at_ids + 8 * ((uint64_t)at + m0), sizeof *s->ids * n, s->ids)) return -1;
    return (int)np;
}

/* ---- the k nearest ---- */

static int by_est(const void *a, const void *b) {
    const float x = ((const Found *)a)->est, y = ((const Found *)b)->est;
    return (x > y) - (x < y);
}

/* Puts more of s->found in order: at least the first n of them, those with the
 * least estimates (seldom are more looked at, of the many that may be near). */
static void sort_first(Sure *s, size_t n) {
    Found *v = s->found.items;
    size_t lo = s->sorted, hi = s->found.len;
    if (n < 2 * lo + 1024) n = 2 * lo + 1024;
    if (n > hi) n = hi;
    while (n > lo && n < hi) { /* (those before v[lo] are among the first n, those from v[hi] on are not) */
        const float mid = v[lo + (hi - lo) / 2].est;
        size_t i = lo, j = hi - 1;
        for (;;) {
            while (v[i].est < mid) i++;
            while (v[j].est > mid) j--;
            if (i >= j) break;
            const Found t = v[i];
            v[i++] = v[j];
            v[j--] = t;
        }
        /* (v[i] is mid if i == j) */
        if (n <= i) hi = i;
        else if (n > i + (i == j)) lo = i + (i == j);
        else break;
    }
    qsort(v + s->sorted, n - s->sorted, sizeof *v, by_est);
    s->sorted = n;
}

static int by_id(const void *a, const void *b) {
    const int64_t x = *(const int64_t *)a, y = *(const int64_t *)b;
    return (x > y) - (x < y);
}

/* Fills s->found with all rows that are not certainly farther than the m-th
 * smallest of the distances that rows certainly do not exceed (the kd among
 * them), the most promising first. That distance, half its square, is *lim. */
static bool gather(Sure *s, size_t m, const double *kd, size_t nkd, float *lim, IvfStats *st) {
    const IvfFile *f = s->f;
    IvfOrder *ord = arena_alloc_raw(s->a, sizeof *ord * (size_t)f->nlist);
    int nord = f->nlist;
    for (int c = 0; c < nord; c++) ord[c] = ivf_file_order(f, s->qn, s->qq, c);
    ivf_ord_heapify(ord, nord);
    IvfNear most = {arena_alloc_raw(s->a, sizeof(double) * (m + 1)), 0, m};
    for (size_t i = 0; i < nkd; i++) ivf_near_add(&most, f->l2 ? kd[i] * kd[i] / 2 : kd[i]);
    s->found.len = 0;
    s->lists = 0;
    s->left = 0;
    while (nord > 0) {
        *lim = most.n == m ? (float)(most.h[0] * (1 + 1e-6) + 1e-7) : INFINITY;
        const double kth = f->l2 ? sqrt(2 * (double)*lim) : *lim;
        if (ord[0].lb > kth + 1e-6 + 1e-6 * kth) break;
        const IvfOrder o = ivf_ord_pop(ord, &nord);
        st->lists_scanned++;
        const int n = list_left(s, &o, kth, *lim);
        if (n < 0) return false;
        for (int i = 0; i < n; i++) {
            ivf_near_add(&most, s->high[i]);
            vec_push(&s->found, ((Found){s->est[i], s->low[i], s->ids[s->some[i]]}));
        }
    }
    *lim = most.n == m ? (float)(most.h[0] * (1 + 1e-6) + 1e-7) : INFINITY;
    size_t n = 0;
    for (size_t i = 0; i < s->found.len; i++) {
        s->found.items[n] = s->found.items[i];
        n += s->found.items[i].low <= *lim;
    }
    s->found.len = n;
    s->sorted = 0;
    return true;
}

static bool nearest(Sure *s, size_t k, const int64_t *known, size_t nknown, const double *kd, size_t nkd, const IvfRowTest *test, size_t max_rows, IvfStats *st) {
    IvfNear top = {arena_alloc_raw(s->a, sizeof(double) * (k + 1)), 0, k};
    for (size_t i = 0; i < nkd; i++) ivf_near_add(&top, kd[i]);
    /* (a filter: how many rows it takes to find k that it keeps shows after the first ones) */
    size_t asked = 0, kept = 0, ntested = 0;
    int64_t *tested = NULL;
    for (double m = test->all ? (double)k : 4 * (double)k + 16; m <= (double)s->f->total / 8;) {
        float lim;
        st->lists_scanned = 0;
        if (!gather(s, (size_t)m, kd, nkd, &lim, st)) return false;
        /* (the k-th distance is about the k-th estimate: how many can be that near?) */
        const double need = test->all ? (double)k : 1.5 * (double)k * (double)(asked + 1) / (double)(kept + 1);
        if ((test->all || asked) && need < (double)s->found.len) {
            sort_first(s, (size_t)need + 1);
            const float about = s->found.items[(size_t)need].est;
            size_t n = 0;
            for (size_t i = 0; i < s->found.len; i++) n += s->found.items[i].low <= about;
            if (n > max_rows) return false;
        }
        for (size_t i = 0; i < s->found.len; i++) {
            if (i == s->sorted) sort_first(s, i + 1);
            const Found *x = &s->found.items[i];
            if (x->low > ivf_file_half(s->f, &top) || (nknown && ivf_in_sorted(known, nknown, x->id)) || (ntested && ivf_in_sorted(tested, ntested, x->id))) continue;
            if (++st->rows_tested > max_rows) return false;
            double d;
            bool stop = false;
            if (!test->dist(test->ud, x->id, &d, &stop)) {
                if (stop) return false;
                continue;
            }
            if (top.n == k && d > top.h[0]) continue;
            asked++;
            if (asked % 64 == 0 && (k - top.n) * (asked + 1) > (kept + 1) * max_rows) return false;
            if (test->keep(test->ud, d, &stop)) ivf_near_add(&top, d), kept++;
            if (stop) return false;
        }
        /* (a row that is not among those found is farther than lim) */
        if (!isfinite(lim) || ivf_file_half(s->f, &top) <= lim) return true;
        int64_t *ids = arena_alloc_raw(s->a, sizeof *ids * (s->found.len + 1));
        ntested = s->found.len;
        for (size_t i = 0; i < ntested; i++) ids[i] = s->found.items[i].id;
        qsort(ids, ntested, sizeof *ids, by_id);
        tested = ids;
        m = fmax(4 * m, 1.5 * (double)k * (double)(asked + 1) / (double)(kept + 1));
    }
    return false;
}

bool ivf_sure_search(IvfFile *f, Pager *p, const float *q, uint32_t dims, size_t k, const int64_t *known, size_t nknown,
                     const double *kd, size_t nkd, const IvfRowTest *test, size_t max_rows, Arena *a, IvfStats *st) {
    Sure s;
    const bool ok = k && sure_begin(&s, f, p, q, dims, a) && nearest(&s, k, known, nknown, kd, nkd, test, max_rows, st);
    if (k) vec_free(&s.found);
    return ok;
}

/* ---- all within a distance ---- */

bool ivf_file_range(IvfFile *f, Pager *p, const float *q, uint32_t dims, double below, const int64_t *known, size_t nknown,
                    const IvfRowTest *test, size_t max_rows, Arena *a, IvfStats *st) {
    memset(st, 0, sizeof *st);
    st->lists = (size_t)f->nlist;
    Sure s;
    if (!sure_begin(&s, f, p, q, dims, a)) return false;
    const IvfNear at = {.h = &below, .n = 1, .k = 1};
    const float lim = ivf_file_half(f, &at);
    int64_t *found = arena_alloc_raw(a, sizeof *found * (max_rows + 1));
    size_t n = 0, seen = 0;
    for (int c = 0; c < f->nlist; c++) {
        const IvfOrder o = ivf_file_order(f, s.qn, s.qq, c);
        seen += f->start[c + 1] - f->start[c];
        if (o.lb > below + 1e-6 + 1e-6 * below) continue;
        st->lists_scanned++;
        const int np = list_left(&s, &o, below, lim);
        const bool many = seen * 16 > f->total && (double)n * (double)f->total > 2 * (double)max_rows * (double)seen; /* (they will be, if it goes on so) */
        if (np < 0 || many || n + (size_t)np > max_rows) return false;
        for (int i = 0; i < np; i++) found[n++] = s.ids[s.some[i]];
    }
    if (n) qsort(found, n, sizeof *found, by_id); /* (the table's pages one after the other) */
    for (size_t i = 0; i < n; i++) {
        if (nknown && ivf_in_sorted(known, nknown, found[i])) continue;
        st->rows_tested++;
        double d;
        bool stop = false;
        if (test->dist(test->ud, found[i], &d, &stop) && d <= below) test->keep(test->ud, d, &stop);
        if (stop) return false;
    }
    return true;
}
