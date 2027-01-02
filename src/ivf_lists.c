/* The member lists of an ivf index: made from the entries' list numbers,
 * sorted by the distance to the centroid, with copies of their codes in
 * the same order, so that a search reads each list in one go. */
#include "ivf_int.h"

#include <stdlib.h>
#include <string.h>

#include "bigmem.h"
#include "methods.h"
#include "threads.h"
#include "util.h"

/* ---- sorting: a member's distance (as bits, which are ordered like the
 * numbers when these are not negative) above its entry number ---- */

static int by_key(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

static void sort_keys(uint64_t *v, size_t n, int depth) {
    while (n > 16) {
        if (depth-- == 0) { /* (an unlucky order) */
            qsort(v, n, sizeof *v, by_key);
            return;
        }
        uint64_t a = v[0], b = v[n / 2], c = v[n - 1], p = a < b ? (b < c ? b : a < c ? c : a) : (a < c ? a : b < c ? c : b);
        size_t lo = 0, hi = n - 1;
        for (;;) {
            while (v[lo] < p) lo++;
            while (v[hi] > p) hi--;
            if (lo >= hi) break;
            uint64_t t = v[lo];
            v[lo++] = v[hi];
            v[hi--] = t;
        }
        size_t left = hi + 1;
        if (left > n - left) {
            sort_keys(v + left, n - left, depth);
            n = left;
        } else {
            sort_keys(v, left, depth);
            v += left, n -= left;
        }
    }
    for (size_t i = 1; i < n; i++) {
        uint64_t x = v[i];
        size_t at = i;
        for (; at && v[at - 1] > x; at--) v[at] = v[at - 1];
        v[at] = x;
    }
}

/* ---- the copies of the codes ---- */

/* ---- area list_codes, method centred ----
 *
 * A row's bound is a ± |q||e|, where e is what its codes miss: as if e
 * pointed at the query. With u the direction of the list's centroid, e =
 * t·u + e' (t = e·u, e' across u) and q = α·u + q' just so:
 *
 *     q·e = α·t + q'·e',   |q'·e'| ≤ sqrt(|q|² − α²) · sqrt(|e|² − t²)
 *
 * which is as certain, and narrower the more of q lies along u: a query near
 * a list has most of its length there, and e, being rounding, hardly any.
 * t and |e'| are known when the copies are made, α per list and query. */

int ivf_centred_mode(void) {
    static int mode = -1;
    int v = __atomic_load_n(&mode, __ATOMIC_RELAXED);
    if (v < 0) {
        const char *m = default_method("list_codes");
        v = strcmp(m, "centred") == 0 ? 1 : strcmp(m, "ab") == 0 ? 2 : 0;
        __atomic_store_n(&mode, v, __ATOMIC_RELAXED);
    }
    return v;
}

_Thread_local bool ivf_centred_plain;

double ivf_centre_len(const float *c, uint32_t dims) {
    enum { W = 8 }; /* (sums side by side: the compiler makes them vector code) */
    double ss[W] = {0}, s = 0;
    uint32_t j = 0;
    for (; j + W <= dims; j += W) {
        for (int i = 0; i < W; i++) ss[i] += (double)c[j + i] * (double)c[j + i];
    }
    for (; j < dims; j++) s += (double)c[j] * (double)c[j];
    for (int i = 0; i < W; i++) s += ss[i];
    return s > 1e-60 && s < 1e60 ? sqrt(s) : 0;
}

/* What the codes of a member miss, e = x − codes·inv (x: its vector of unit
 * length), along the centroid c of length len: t = e·c / len, and the length
 * of the rest. The vector itself is not read (a million scattered rows are
 * most of a second): x·c follows from the member's distance r to the
 * centroid, which the list has, as (1 + |c|² − r²) / 2, and |e| is the
 * column's copy's. r is the distance of floats: within r·(1e-6·r + 1e-4), as
 * the bounds of ivf_int.h take it (it differs from the vector's by some 1e-8
 * where measured); ivf_centre_slack is what that and the rounding of the
 * rest can make of t, and the search allows for it. */
void ivf_centre_row(double r, const int8_t *restrict codes, double inv, double err, const float *restrict c, double len,
                    uint32_t d, float *along, float *across) {
    const double tslack = ivf_centre_slack(r, len);
    enum { W = 8 }; /* (sums side by side: the compiler makes them vector code) */
    double cs[W] = {0}, cd = 0;
    uint32_t j = 0;
    for (; j + W <= d; j += W) {
        for (int i = 0; i < W; i++) cs[i] += (double)codes[j + i] * (double)c[j + i];
    }
    for (; j < d; j++) cd += (double)codes[j] * (double)c[j];
    for (int i = 0; i < W; i++) cd += cs[i];
    const double t = ((1 + len * len - r * r) / 2 - cd * inv) / len;
    const double least = fabs(t) > tslack ? fabs(t) - tslack : 0; /* (of what lies along: the rest is no longer than this leaves) */
    const double rest = err * err - least * least;
    *along = (float)t;
    *across = (float)(sqrt(rest > 0 ? rest : 0) * (1 + 1e-6));
    if (!isfinite(*along) || !(*across >= 0)) *along = 0, *across = INFINITY;
}

/* (2e-5: the row as the index sees it is of unit length up to the rounding
 * of its own square, a sum of up to 4096 floats, and so is what is taken
 * for its product with c) */
double ivf_centre_slack(double radius, double len) {
    return len > 0 ? (radius * (1e-6 * radius + 1e-4) + 2e-5) / len : 0;
}

/* The part of the query qn (qq = |qn|²) along the centroid c of length len,
 * and no less than the length of the rest. The product is one of floats: its
 * rounding, and that of qq, are some millionths of qq (a few hundred-
 * thousandths at most, with 4096 numbers). slack: what along·t may be off by
 * for the rows of a list of that radius. A centroid without a direction (len
 * 0): all of the query across, as the copies of such a list were made. */
void ivf_centre_query(const float *c, double len, double radius, const float *qn, double qq, uint32_t dims, double *along,
                      double *across, double *slack) {
    const double al = len > 0 ? (double)ivf_dotf(qn, c, dims) / len : 0;
    const double rest = qq - al * al;
    *along = al;
    *across = sqrt((rest > 0 ? rest : 0) + 1e-4 * qq);
    *slack = (fabs(al) + 3e-5 * sqrt(qq)) * ivf_centre_slack(radius, len);
}

/* L's members' int8 codes and numbers in member order, from the
 * column's copy vc (up to date for the table: codes depend only on the
 * row's vector). */
void ivf_list_copy(const Ivf *ix, IvfList *L, const VCache *vc) {
    const uint32_t d = ix->dims;
    if (L->n > L->ccap) {
        L->ccap = L->n + L->n / 4 + 8;
        mem_free(L->cc_mem);
        L->cc = L->cc_mem = mem_alloc((size_t)L->ccap * (d + sizeof(CopyRow)) + sizeof(CopyRow));
        L->crow = (CopyRow *)(void *)(L->cc + ((size_t)L->ccap * d + sizeof(CopyRow) - 1) / sizeof(CopyRow) * sizeof(CopyRow));
    }
    /* method centred: cosine (for l2, x·c does not follow from r as closely when the vectors are long) */
    const float *c = ix->cent + (size_t)(L - ix->lists) * d;
    const double len = ivf_centred_mode() && !ix->l2 ? ivf_centre_len(c, d) : 0;
    L->clen = len;
    for (uint32_t m = 0; m < L->n; m++) {
        if (m + 8 < L->n) vcache_prefetch(vc, slots_pos(&ix->slots, L->ent[m + 8]));
        VcRow r;
        vcache_row(vc, slots_pos(&ix->slots, L->ent[m]), &r);
        memcpy(L->cc + (size_t)m * d, r.codes, d);
        L->crow[m] = (CopyRow){r.inv, r.err, r.csum, 0, r.norm2};
        if (!(len > 0)) continue;
        const double rm = L->r[m];
        if (!(r.inv > 0) || !(r.err >= 0)) L->crow[m].err = INFINITY; /* (a row without codes: not in a list, as a rule) */
        else ivf_centre_row(rm, L->cc + (size_t)m * d, (double)r.inv, (double)r.err, c, len, d, &L->crow[m].t, &L->crow[m].err);
    }
    __atomic_store_n(&L->cok, true, __ATOMIC_RELEASE);
}

static size_t line(size_t n) { return (n + 63) / 64 * 64; }

/* Room for cap members' short codes, those there are kept. */
static void bits_room(const Ivf *ix, IvfList *L, uint32_t cap) {
    size_t first = line((size_t)cap * ix->stride);
    void *mem = mem_alloc(first + (size_t)cap * ix->stride2 + 64);
    uint8_t *at = (uint8_t *)line((uintptr_t)mem);
    if (L->bits) {
        memcpy(at, L->bits, (size_t)L->n * ix->stride);
        memcpy(at + first, L->bits2, (size_t)L->n * ix->stride2);
    }
    mem_free(L->bits_mem);
    L->bits_mem = mem;
    L->bits = at;
    L->bits2 = at + first;
}

typedef struct FillJob {
    Ivf *ix;
    int col;
    const uint8_t *codes; /* the short codes of all entries, or NULL: made here */
    const VCache *vc;     /* the column's int8 copy, or NULL */
    int from, to;         /* lists */
} FillJob;

static void short_codes(const FillJob *j, int c, float *x) {
    const Ivf *ix = j->ix;
    const IvfList *L = &ix->lists[c];
    const size_t both = ix->stride + ix->stride2;
    for (uint32_t m = 0; m < L->n; m++) {
        uint8_t *out = L->bits + (size_t)m * ix->stride, *out2 = L->bits2 + (size_t)m * ix->stride2;
        if (j->codes) {
            if (m + 12 < L->n) {
                const uint8_t *p = j->codes + (size_t)L->ent[m + 12] * both;
                for (size_t o = 0; o < both; o += 64) __builtin_prefetch(p + o);
            }
            const uint8_t *in = j->codes + (size_t)L->ent[m] * both;
            memcpy(out, in, ix->stride);
            memcpy(out2, in + ix->stride, ix->stride2);
        } else {
            if (m + 2 < L->n) {
                const char *v = (const char *)ix->ent[L->ent[m + 2]].row->vals[j->col].u.v;
                for (uint32_t o = 0; o < ix->dims * 4; o += 64) __builtin_prefetch(v + o);
            }
            ivf_row_vec(ix->ent[L->ent[m]].row, j->col, ix->dims, ix->l2, x);
            bits_code(x, ix->cent + (size_t)c * ix->dims, ix->rel + (size_t)c * ix->dims, ix->rnorm[c], ix->dims, out, out2);
        }
    }
}

static void *fill_run(void *arg) {
    FillJob *j = arg;
    Ivf *ix = j->ix;
    uint32_t most = 0;
    for (int c = j->from; c < j->to; c++) {
        if (ix->lists[c].n > most) most = ix->lists[c].n;
    }
    uint64_t *key = xmalloc(sizeof *key * ((size_t)most + 1));
    float *x = xmalloc(sizeof(float) * (ix->dims + 1));
    for (int c = j->from; c < j->to; c++) {
        IvfList *L = &ix->lists[c];
        for (uint32_t m = 0; m < L->n; m++) {
            if (m + 16 < L->n) __builtin_prefetch(&ix->ent[L->ent[m + 16]].r);
            float r = ix->ent[L->ent[m]].r;
            uint32_t b;
            memcpy(&b, &r, 4);
            key[m] = (uint64_t)b << 32 | L->ent[m];
        }
        int depth = 8;
        while (L->n >> (depth / 2)) depth++;
        sort_keys(key, L->n, depth);
        for (uint32_t m = 0; m < L->n; m++) {
            uint32_t b = (uint32_t)(key[m] >> 32);
            L->ent[m] = (uint32_t)key[m];
            memcpy(&L->r[m], &b, 4);
        }
        if (L->bits) short_codes(j, c, x);
        if (L->bits && L->cols) ivf_list_cols(ix, L); /* (in the room share_blocks gave) */
        if (j->vc) ivf_list_copy(ix, L, j->vc);
    }
    free(x);
    free(key);
    return NULL;
}

static void list_r2(IvfList *L) {
    double s = 0;
    for (uint32_t m = 0; m < L->n; m++) s += (double)L->r[m] * L->r[m];
    L->r2 = L->n ? (float)(s / L->n) : 0;
}

static void lists_r2(Ivf *ix) {
    for (int c = 0; c < ix->nlist; c++) list_r2(&ix->lists[c]);
    ivf_est_lists(ix);
}

/* Large blocks for all lists' copies (2 MB pages, few page faults); a list
 * that grows gets memory of its own. */
/* Whether the lists keep their first codes by columns, for the scan by tables. */
static bool with_cols(const Ivf *ix) { return ix->stride && ivf_scan_mode() != 1 && bits_cols_have(ix->dims); }

static void share_blocks(Ivf *ix, bool copies) {
    size_t bits = 64, cc = 64, cols = 64;
    for (int c = 0; c < ix->nlist; c++) {
        size_t n = ix->lists[c].n;
        bits += line(n * ix->stride) + line(n * ix->stride2);
        cc += line(n * ix->dims) + line(n * sizeof(CopyRow));
        if (ix->stride) cols += bits_cols_room(ix->dims, (uint32_t)n);
    }
    mem_free(ix->bits_block);
    mem_free(ix->cc_block);
    mem_free(ix->cols_block);
    ix->bits_block = ix->stride ? mem_alloc(bits) : NULL;
    ix->cc_block = copies ? mem_alloc(cc) : NULL;
    ix->cols_block = with_cols(ix) ? mem_alloc(cols) : NULL;
    uint8_t *b = (uint8_t *)line((uintptr_t)ix->bits_block), *q = (uint8_t *)line((uintptr_t)ix->cc_block);
    uint8_t *k = (uint8_t *)line((uintptr_t)ix->cols_block);
    for (int c = 0; c < ix->nlist; c++) {
        IvfList *L = &ix->lists[c];
        size_t n = L->n;
        mem_free(L->bits_mem);
        mem_free(L->cc_mem);
        L->bits_mem = L->cc_mem = NULL;
        L->bits = L->bits2 = NULL;
        L->cc = NULL;
        L->crow = NULL;
        L->ccap = 0;
        mem_free(L->cols_mem);
        L->cols_mem = NULL;
        L->cols = NULL;
        L->colscap = 0;
        if (ix->cols_block && n) {
            L->cols = k, k += bits_cols_room(ix->dims, (uint32_t)n);
            L->colscap = (uint32_t)((n + BITS_BLOCK - 1) / BITS_BLOCK * BITS_BLOCK);
        }
        if (ix->stride && n) {
            L->bits = b, b += line(n * ix->stride);
            L->bits2 = b, b += line(n * ix->stride2);
        }
        if (copies && n) {
            L->cc = (int8_t *)q, q += line(n * ix->dims);
            L->crow = (CopyRow *)(void *)q, q += line(n * sizeof(CopyRow));
            L->ccap = L->n;
        }
    }
}

void ivf_lists_make(Ivf *ix, int col, const uint8_t *codes, const VCache *vc) {
    uint32_t *count = xcalloc((size_t)ix->nlist + 1, sizeof *count);
    ix->none.len = ix->nzero = ix->nodd = 0;
    for (size_t i = 0; i < ix->slots.n; i++) {
        if (ix->ent[i].list == UINT32_MAX) ivf_none_add(ix, col, (uint32_t)i);
        else count[ix->ent[i].list]++;
    }
    for (int c = 0; c < ix->nlist; c++) {
        IvfList *L = &ix->lists[c];
        L->cok = L->colsok = false;
        if (count[c] > L->cap) {
            L->cap = count[c];
            L->ent = xrealloc(L->ent, sizeof(uint32_t) * L->cap);
            L->r = xrealloc(L->r, sizeof(float) * L->cap);
        }
        L->n = count[c];
        L->bcap = L->n;
        count[c] = 0;
    }
    for (size_t i = 0; i < ix->slots.n; i++) {
        uint32_t l = ix->ent[i].list;
        if (l != UINT32_MAX) ix->lists[l].ent[count[l]++] = (uint32_t)i;
    }
    free(count);
    share_blocks(ix, vc != NULL);
    int nt = threads_max();
    if ((size_t)nt > ix->slots.n / 4096) nt = (int)(ix->slots.n / 4096);
    if (nt < 1) nt = 1;
    FillJob *jobs = xmalloc(sizeof *jobs * (size_t)nt);
    size_t acc = 0;
    int c = 0;
    for (int k = 0; k < nt; k++) { /* shares of about equal member counts */
        jobs[k] = (FillJob){ix, col, codes, vc, c, c};
        size_t goal = ix->slots.n * (size_t)(k + 1) / (size_t)nt;
        while (c < ix->nlist && (acc < goal || k == nt - 1)) acc += ix->lists[c++].n;
        jobs[k].to = c;
    }
    threads_run(jobs, sizeof *jobs, nt, fill_run);
    free(jobs);
    lists_r2(ix);
}

/* A new member: entry e at distance r, item at of the codes given. */
typedef struct NewMember {
    uint32_t list, e, at;
    float r;
} NewMember;

static int by_list(const void *a, const void *b) {
    const NewMember *x = a, *y = b;
    if (x->list != y->list) return x->list < y->list ? -1 : 1;
    return (x->r > y->r) - (x->r < y->r);
}

/* The n new members m (sorted by r) into list L, keeping it sorted by r. */
static void list_merge(const Ivf *ix, IvfList *L, const NewMember *m, uint32_t n, const uint8_t *codes) {
    const size_t w = ix->stride, w2 = ix->stride2;
    L->cok = L->colsok = false;
    if (L->n + n > L->cap) {
        L->cap = L->n + n + L->n / 4 + 16;
        L->ent = xrealloc(L->ent, sizeof(uint32_t) * L->cap);
        L->r = xrealloc(L->r, sizeof(float) * L->cap);
    }
    if (codes && L->n + n > L->bcap) {
        L->bcap = L->n + n + L->n / 4 + 16;
        bits_room(ix, L, L->bcap);
    }
    uint32_t end = L->n; /* members before it are in place … */
    for (uint32_t k = n; k-- > 0;) { /* … those after the k-th new one, too */
        uint32_t lo = 0, hi = end;
        while (lo < hi) {
            uint32_t mid = (lo + hi) / 2;
            if (L->r[mid] <= m[k].r) lo = mid + 1;
            else hi = mid;
        }
        const uint32_t to = lo + k, move = end - lo;
        memmove(L->ent + to + 1, L->ent + lo, sizeof(uint32_t) * move);
        memmove(L->r + to + 1, L->r + lo, sizeof(float) * move);
        if (codes) {
            const uint8_t *code = codes + m[k].at * (w + w2);
            memmove(L->bits + (to + 1) * w, L->bits + lo * w, w * move);
            memmove(L->bits2 + (to + 1) * w2, L->bits2 + lo * w2, w2 * move);
            memcpy(L->bits + to * w, code, w);
            memcpy(L->bits2 + to * w2, code + w, w2);
        }
        L->ent[to] = m[k].e;
        L->r[to] = m[k].r;
        end = lo;
    }
    L->n += n;
}

void ivf_lists_keep(Ivf *ix, const uint32_t *map) {
    for (int c = 0; c < ix->nlist; c++) {
        IvfList *L = &ix->lists[c];
        uint32_t o = 0;
        for (uint32_t m = 0; m < L->n; m++) {
            uint32_t e = map[L->ent[m]];
            if (e == UINT32_MAX) continue;
            if (ix->stride && o != m) {
                memcpy(L->bits + o * ix->stride, L->bits + m * ix->stride, ix->stride);
                memcpy(L->bits2 + o * ix->stride2, L->bits2 + m * ix->stride2, ix->stride2);
            }
            L->ent[o] = e;
            L->r[o++] = L->r[m];
        }
        if (o != L->n) L->cok = L->colsok = false;
        L->n = o;
    }
}

void ivf_list_drop(Ivf *ix, uint32_t e) {
    IvfList *L = &ix->lists[ix->ent[e].list];
    const float r = ix->ent[e].r;
    uint32_t m = 0, hi = L->n;
    while (m < hi) { /* the first member that far away */
        uint32_t mid = (m + hi) / 2;
        if (L->r[mid] < r) m = mid + 1;
        else hi = mid;
    }
    while (m < L->n && L->ent[m] != e) m++;
    if (m == L->n) return;
    const uint32_t after = --L->n - m;
    memmove(L->ent + m, L->ent + m + 1, sizeof *L->ent * after);
    memmove(L->r + m, L->r + m + 1, sizeof *L->r * after);
    if (ix->stride) {
        memmove(L->bits + m * ix->stride, L->bits + (m + 1) * ix->stride, after * ix->stride);
        memmove(L->bits2 + m * ix->stride2, L->bits2 + (m + 1) * ix->stride2, after * ix->stride2);
    }
    L->cok = L->colsok = false;
    list_r2(L);
}

void ivf_lists_add(Ivf *ix, int col, const uint32_t *todo, size_t n, const uint8_t *codes) {
    NewMember *m = xmalloc(sizeof *m * (n + 1));
    size_t k = 0;
    for (size_t i = 0; i < n; i++) {
        const IvfEntry *e = &ix->ent[todo[i]];
        if (e->list == UINT32_MAX) ivf_none_add(ix, col, todo[i]);
        else m[k++] = (NewMember){e->list, todo[i], (uint32_t)i, e->r};
    }
    if (k > 1) qsort(m, k, sizeof *m, by_list);
    for (size_t i = 0, j; i < k; i = j) {
        for (j = i; j < k && m[j].list == m[i].list;) j++;
        list_merge(ix, &ix->lists[m[i].list], m + i, (uint32_t)(j - i), codes);
        list_r2(&ix->lists[m[i].list]);
    }
    free(m);
    ivf_est_added(ix, col, todo, n);
    ivf_est_lists(ix);
}

void ivf_lists_free(Ivf *ix) {
    for (int c = 0; c < ix->nlist; c++) {
        free(ix->lists[c].ent);
        free(ix->lists[c].r);
        mem_free(ix->lists[c].cc_mem);
        mem_free(ix->lists[c].bits_mem);
        mem_free(ix->lists[c].cols_mem);
    }
    free(ix->lists);
    mem_free(ix->bits_block);
    mem_free(ix->cols_block);
    mem_free(ix->cc_block);
}

void ivf_list_cols(const Ivf *ix, IvfList *L) {
    if (L->n > L->colscap || !L->cols) { /* (grown out of its part of cols_block, or never there: room of its own) */
        mem_free(L->cols_mem);
        L->colscap = (L->n + L->n / 8 + BITS_BLOCK) / BITS_BLOCK * BITS_BLOCK;
        L->cols_mem = mem_alloc(bits_cols_room(ix->dims, L->colscap) + 64);
        L->cols = (uint8_t *)line((uintptr_t)L->cols_mem);
    }
    bits_cols_make(L->bits, L->n, ix->dims, L->cols);
    __atomic_store_n(&L->colsok, true, __ATOMIC_RELEASE);
}

int ivf_scan_mode(void) {
    static int mode = -1; /* (read once; the same for every index and thread) */
    int m = __atomic_load_n(&mode, __ATOMIC_RELAXED);
    if (m < 0) {
        const char *env = getenv("MINIDB_IVF_SCAN");
        m = !env ? !bits_cols_faster() : strcmp(env, "planes") == 0 ? 1 : strcmp(env, "ab") == 0 ? 2 : 0;
        __atomic_store_n(&mode, m, __ATOMIC_RELAXED);
    }
    return m;
}
