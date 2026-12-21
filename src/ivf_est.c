/* Method ivf_est: when to stop reading lists (see ivf_int.h, "The
 * estimate").
 *
 * A bound says how near a list's rows can be at most; here statistics say
 * how many of them are likely to be nearer than the k-th best so far. In
 * the squared distance D of the vectors as the index sees them, the rows
 * of list L are spread around mid(L), the distance to the mean of its
 * rows, with the standard deviation 2·√(E·v): E = the rows' mean squared
 * distance from that mean, v = the share of it that lies in the direction
 * of the query. v is measured per query on a fixed sample of rows of all
 * lists. How often a row is z standard deviations nearer than mid(L) was
 * counted at the build with rows as queries (tail): real embeddings have
 * many more such rows than the normal distribution. It is counted apart
 * by how near the query is to the list: only near ones see the rows whose
 * mean is not where the centroid says (a cluster split into a large list
 * and some small ones around single rows). */
#include "ivf_int.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "amx.h"
#include "distance.h"
#include "threads.h"
#include "util.h"

enum {
    SPREAD_ROWS = 256, /* the sample that gives v */
    TAIL_ROWS = 4096,  /* rows and … */
    TAIL_QUERIES = 128, /* … queries the tail is counted on */
    TAIL_MIN = 30,     /* fewer rows than this in the rest: extrapolated */
    CLASS_MIN = 200,   /* pairs of a row and a query that a tail needs */
    BLOCK = 64         /* rows multiplied at a time */
};
enum { NEARS = 6 };
static const float near_edge[NEARS - 1] = {1.4f, 2, 2.8f, 4, 5.6f}; /* |q − c|² / the rows' mean of it */
#define Z0 (-4.0f)
#define Z_STEPS 16.0f /* per standard deviation */

struct IvfEst {
    int ns;
    float *vec;      /* ns × dims */
    IvfBytes *vec8; /* the same in 8 bits (NULL: no such kernel) */
    float *norm2;
    uint32_t *list;
    float tail[NEARS][IVF_TAIL]; /* share of rows at z ≥ Z0 + i / Z_STEPS */
    float off, off2; /* the errors of the short codes' estimates, in units of what they state */
};

void ivf_est_free(IvfEst *e) {
    if (!e) return;
    free(e->vec);
    ivf_bytes_free(e->vec8);
    free(e->norm2);
    free(e->list);
    free(e);
}

/* Per list: mid = off − slope · q·c (+ |q|² for l2); 2·√E and its inverse;
 * 1 / r²; the number of rows. */
enum { S_OFF, S_SLOPE, S_SD, S_ISD, S_IR2, S_ROWS, NSTAT };

/* 16 floats at a time, with whatever registers the processor has. */
typedef float vf __attribute__((vector_size(64), aligned(4), may_alias));
typedef int vi __attribute__((vector_size(64), aligned(4), may_alias));
#define LANES 16
static int padded(int n) { return (n + LANES - 1) / LANES * LANES; }

#define load(p) (*(const vf *)(const void *)(p)) /* (a function could not return one everywhere) */
/* near_of for 16 at once. */
static inline void nearness(const vf *ratio, vi *near) {
    *near = (vi){0};
    for (int i = 0; i < NEARS - 1; i++) *near -= *ratio >= near_edge[i];
}

/* mid and 1/(2·√E) of list L for a query with q·c = qc. */
static inline void list_mid(const Ivf *ix, const IvfList *L, double qq, double cc, double qc, double *mid, double *ise) {
    double e;
    if (ix->l2) {
        e = L->r2;
        *mid = qq + cc - 2 * qc + e;
    } else { /* unit vectors around a unit centroid: their mean is rho·c */
        double rho = 1 - L->r2 / 2;
        if (rho < 0) rho = 0;
        e = 1 - rho * rho;
        *mid = 2 - 2 * rho * qc;
    }
    *ise = 0.5 / sqrt(e > 1e-12 ? e : 1e-12);
}

static inline int near_of(const IvfList *L, double d2) {
    float w = (float)(d2 / (L->r2 > 1e-9f ? L->r2 : 1e-9f));
    int i = 0;
    while (i < NEARS - 1 && w >= near_edge[i]) i++;
    return i;
}

static inline float tail_at(const IvfEst *e, int near, float z) {
    float x = (z - Z0) * Z_STEPS;
    return x <= 0 ? 1.0f : e->tail[near][x < IVF_TAIL - 1 ? (int)x : IVF_TAIL - 1];
}

/* v from the products d of the query with the sample rows, qc those with
 * the centroids. */
static double spread(const Ivf *ix, const IvfEst *e, double qq, const float *qc, const float *d) {
    double sum = 0;
    for (int i = 0; i < e->ns; i++) {
        uint32_t l = e->list[i];
        double mid, ise;
        list_mid(ix, &ix->lists[l], qq, ix->cnorm[l], qc[l], &mid, &ise);
        double z = (mid - (qq + e->norm2[i] - 2.0 * d[i])) * ise;
        sum += z * z;
    }
    double v = sum / e->ns;
    return v > 1e-12 ? v : 1e-12;
}

/* ---- the tail ---- */

typedef struct TailJob {
    const Ivf *ix;
    const IvfEst *e;
    int col, nq;
    const float *q;     /* nq × dims */
    const AmxMat *tile; /* the same for AMX or AVX-512 BF16, else NULL */
    const float *qq;    /* |q|² (0: no query) */
    const float *isv;   /* 1/√v per query */
    float *qc;          /* nlist × nq: the queries' products with the centroids */
    int from, to;       /* the centroids this job multiplies */
    size_t lo, hi, rows; /* its rows lo … hi of rows, spread over the table */
    uint64_t hist[NEARS][IVF_TAIL + 1]; /* by z, below Z0 first */
} TailJob;

/* out[t · nq + i] = x_t · q_i for the T rows (of dims floats) at x. */
static void products(const TailJob *j, const float *x, int T, float *out) {
    static const float zero[TAIL_QUERIES] = {0};
    if (j->tile) {
        uint16_t *xb = amx_act(j->tile, x, T);
        amx_linear(j->tile, xb, T, zero, 0, j->nq, out);
        free(xb);
        return;
    }
    for (int t = 0; t < T; t++) ivf_dots(x + (size_t)t * j->ix->dims, j->q, j->ix->dims, j->nq, out + (size_t)t * (size_t)j->nq);
}

static void *centroids_run(void *arg) {
    TailJob *j = arg;
    for (int c = j->from; c < j->to; c += BLOCK) {
        int T = j->to - c < BLOCK ? j->to - c : BLOCK;
        products(j, j->ix->cent + (size_t)c * j->ix->dims, T, j->qc + (size_t)c * (size_t)j->nq);
    }
    return NULL;
}

/* 1/√v of every query, as spread() has it. */
static void spreads(const TailJob *j, float *isv) {
    const Ivf *ix = j->ix;
    const IvfEst *e = j->e;
    const size_t w = (size_t)padded(ix->nlist);
    float *p = xmalloc(sizeof(float) * (size_t)e->ns * (size_t)j->nq);
    products(j, e->vec, e->ns, p);
    double sum[TAIL_QUERIES] = {0};
    for (int i = 0; i < e->ns; i++) {
        const float *stat = ix->lstat + e->list[i], *qc = j->qc + (size_t)e->list[i] * (size_t)j->nq;
        for (int q = 0; q < j->nq; q++) {
            float z = (stat[S_OFF * w] - e->norm2[i] - stat[S_SLOPE * w] * qc[q] + 2 * p[(size_t)i * (size_t)j->nq + (size_t)q] -
                       (ix->l2 ? 0 : j->qq[q])) * stat[S_ISD * w];
            sum[q] += (double)z * z;
        }
    }
    for (int q = 0; q < j->nq; q++) isv[q] = (float)(1 / sqrt(sum[q] > 0 ? sum[q] / e->ns : 1e-12));
    free(p);
}

static void *tail_run(void *arg) {
    TailJob *j = arg;
    const Ivf *ix = j->ix;
    const uint32_t dims = ix->dims;
    const size_t w = (size_t)padded(ix->nlist);
    float *x = xmalloc(sizeof(float) * BLOCK * dims + 1), *d = xmalloc(sizeof(float) * BLOCK * (size_t)j->nq);
    uint32_t list[BLOCK];
    for (size_t i = j->lo; i < j->hi;) {
        int T = 0;
        for (; T < BLOCK && i < j->hi; i++) {
            const IvfEntry *en = &ix->ent[i * ix->nent / j->rows];
            if (i + 6 < j->hi) __builtin_prefetch(ix->ent[(i + 6) * ix->nent / j->rows].row);
            if (i + 3 < j->hi) { /* (rows all over memory) */
                const Value *v = &ix->ent[(i + 3) * ix->nent / j->rows].row->vals[j->col];
                for (uint32_t o = 0; v->type == VT_VECTOR && o < dims * 4; o += 64) __builtin_prefetch((const char *)v->u.v + o);
            }
            if (en->list == UINT32_MAX || !ivf_row_vec(en->row, j->col, dims, ix->l2, x + (size_t)T * dims)) continue;
            list[T++] = en->list;
        }
        products(j, x, T, d);
        for (int t = 0; t < T; t++) {
            const float *stat = ix->lstat + list[t], *qc = j->qc + (size_t)list[t] * (size_t)j->nq;
            const float *xt = x + (size_t)t * dims, *dt = d + (size_t)t * (size_t)j->nq;
            const float xx = ivf_dotf(xt, xt, dims), cc = ix->cnorm[list[t]], own = ix->l2 ? 0 : 1;
            const float off = stat[S_OFF * w] - xx, slope = stat[S_SLOPE * w], isd = stat[S_ISD * w], ir2 = stat[S_IR2 * w];
            for (int q = 0; q < j->nq; q += LANES) { /* (nq is a multiple of it) */
                vf p = load(qc + q), qq = load(j->qq + q);
                /* mid − D: the |q|² in both cancel for l2, for cosine off has none */
                vf z = (off - slope * p + 2 * load(dt + q) - own * qq) * isd * load(j->isv + q);
                vf at = (z - Z0) * Z_STEPS + 1;
                vf ratio = (qq + cc - 2 * p) * ir2;
                vi low = at >= 1, high = at < IVF_TAIL, near;
                nearness(&ratio, &near);
                vi bin = __builtin_convertvector((vf)((vi)at & low), vi);
                bin = (bin & high) | (IVF_TAIL & ~high);
                for (int k = 0; k < LANES; k++) {
                    if (qq[k] > 0) j->hist[near[k]][bin[k]]++;
                }
            }
        }
    }
    free(d);
    free(x);
    return NULL;
}

/* The shares from counts by z. Where few rows are left the tail goes on
 * as it fell over the last standard deviation. */
static void tail_from(const double *hist, float *tail) {
    double above[IVF_TAIL], n = hist[0], sum = 0;
    for (int i = IVF_TAIL; i-- > 0;) above[i] = sum += hist[i + 1];
    n += sum;
    const int one = (int)Z_STEPS;
    int last = 0;
    while (last + 1 < IVF_TAIL && above[last + 1] >= (n > 5000 ? TAIL_MIN : TAIL_MIN / 4)) last++;
    double fall = last >= one && above[last] > 0 ? pow(above[last] / above[last - one], 1.0 / one) : 0.8;
    if (fall > 0.97) fall = 0.97;
    for (int i = 0; i < IVF_TAIL; i++) {
        tail[i] = (float)(i <= last && n > 0 ? above[i] / n : i ? tail[i - 1] * fall : 1);
        if (tail[i] < 1e-30f) tail[i] = 1e-30f;
    }
}

static void count_tail(const Ivf *ix, IvfEst *e, int col) {
    size_t nl = (size_t)ix->nlist, rows = ix->nent < TAIL_ROWS ? ix->nent : TAIL_ROWS;
    float *q = xcalloc((size_t)TAIL_QUERIES * ix->dims, sizeof(float)), *qc = xcalloc(TAIL_QUERIES * nl, sizeof(float));
    float qq[TAIL_QUERIES] = {0}, isv[TAIL_QUERIES] = {0};
    for (size_t i = 0; i < TAIL_QUERIES; i++) { /* (not the rows counted: between them) */
        const IvfEntry *en = &ix->ent[(i * 2 + 1) * ix->nent / (2 * TAIL_QUERIES)];
        float *x = q + i * ix->dims;
        if (en->list != UINT32_MAX && ivf_row_vec(en->row, col, ix->dims, ix->l2, x)) qq[i] = ivf_dotf(x, x, ix->dims);
    }
    AmxMat *tile = amx_ready() ? amx_pack(q, TAIL_QUERIES, (int)ix->dims) : NULL;
    int nt = threads_max();
    if (nt > 8) nt = 8;
    TailJob *jobs = xcalloc((size_t)nt, sizeof *jobs);
    for (int k = 0; k < nt; k++) {
        jobs[k] = (TailJob){.ix = ix, .e = e, .col = col, .nq = TAIL_QUERIES, .q = q, .tile = tile, .qq = qq, .isv = isv,
                            .qc = qc, .from = ix->nlist * k / nt, .to = ix->nlist * (k + 1) / nt, .rows = rows,
                            .lo = rows * (size_t)k / (size_t)nt, .hi = rows * (size_t)(k + 1) / (size_t)nt};
    }
    threads_run(jobs, sizeof *jobs, nt, centroids_run);
    spreads(jobs, isv);
    threads_run(jobs, sizeof *jobs, nt, tail_run);
    amx_free(tile);
    double hist[IVF_TAIL + 1] = {0};
    for (int near = 0; near < NEARS; near++) {
        for (int k = 0; k < nt; k++) {
            for (int i = 0; i <= IVF_TAIL; i++) hist[i] += (double)jobs[k].hist[near][i];
        }
        tail_from(hist, e->tail[near]);
        double n = 0;
        for (int i = 0; i <= IVF_TAIL; i++) n += hist[i];
        if (n >= CLASS_MIN) memset(hist, 0, sizeof hist); /* (few pairs: counted with the next ones too) */
    }
    free(jobs);
    free(q);
    free(qc);
}

/* What the estimates from the short codes really get wrong, measured on
 * rows as queries and others of their lists (never less than stated): the
 * codes' errors are not quite like random ones when all rows of a list lie
 * to one side of its centroid, or few dimensions matter. */
static void measure_errors(const Ivf *ix, IvfEst *e, int col) {
    enum { QUERIES = 96, MEMBERS = 10 };
    const uint32_t dims = ix->dims;
    float *q = xmalloc(sizeof(float) * (dims + 1)), *x = xmalloc(sizeof(float) * (dims + 1));
    double sum = 0, sum2 = 0;
    int n = 0;
    Arena a;
    arena_init(&a, 16 * 1024);
    for (size_t i = 0; i < QUERIES; i++) {
        const uint32_t at = (uint32_t)((i * 2 + 1) * ix->nent / (2 * QUERIES)), l = ix->ent[at].list;
        if (l == UINT32_MAX || !ivf_row_vec(ix->ent[at].row, col, dims, ix->l2, q)) continue;
        const IvfList *L = &ix->lists[l];
        const float *c = ix->cent + (size_t)l * dims;
        double d2 = pow(distance_l2(q, c, dims), 2), qq = ivf_dotf(q, q, dims), p = ivf_dotf(q, c, dims);
        BitQuery b;
        arena_reset(&a);
        bits_query(&b, q, dims, &a);
        for (uint32_t k = 0; k < MEMBERS && k < L->n; k++) {
            uint32_t m = (uint32_t)((uint64_t)k * L->n / MEMBERS), other = L->ent[m];
            if (L->n < MEMBERS) m = k, other = L->ent[k];
            if (other == at || !ivf_row_vec(ix->ent[other].row, col, dims, ix->l2, x)) continue;
            double t = pow(distance_l2(x, q, dims), 2) / 2;
            uint32_t pick;
            float est, low, err2;
            const uint8_t *code = L->bits + (size_t)m * ix->stride, *code2 = L->bits2 + (size_t)m * ix->stride2;
            bits_scan(&b, code, 1, (float)(qq / 2 - p), 1, INFINITY, &pick, &est, &low);
            double est2 = bits_refine(&b, code, code2, (float)(qq / 2 - p), &err2);
            /* (what rounding does to numbers this large is allowed for apart) */
            double err = (est - low) * sqrt(d2 + b.round) + ivf_d2_error(qq, ix->cnorm[l]),
                   e2 = err2 * sqrt(d2 + b.round2) + ivf_d2_error(qq, ix->cnorm[l]);
            sum += pow((est - t) / err, 2), sum2 += pow((est2 - t) / e2, 2);
            n++;
        }
    }
    e->off = n && sum > n ? (float)sqrt(sum / n) : 1;
    e->off2 = n && sum2 > n ? (float)sqrt(sum2 / n) : 1;
    arena_free(&a);
    free(q);
    free(x);
}

void ivf_est_make(Ivf *ix, int col) {
    ivf_est_free(ix->est);
    ix->est = NULL;
    ix->est_rows = ix->nent;
    if (ix->nbad || ix->nent < IVF_EST_ROWS) return;
    uint32_t dims = ix->dims;
    IvfEst *e = xcalloc(1, sizeof *e);
    e->vec = xmalloc(sizeof(float) * SPREAD_ROWS * dims);
    e->norm2 = xmalloc(sizeof(float) * SPREAD_ROWS);
    e->list = xmalloc(sizeof(uint32_t) * SPREAD_ROWS);
    for (size_t i = 0; i < SPREAD_ROWS; i++) {
        const IvfEntry *en = &ix->ent[i * ix->nent / SPREAD_ROWS];
        float *x = e->vec + (size_t)e->ns * dims;
        if (en->list == UINT32_MAX || !ivf_row_vec(en->row, col, dims, ix->l2, x)) continue;
        e->norm2[e->ns] = ivf_dotf(x, x, dims);
        e->list[e->ns++] = en->list;
    }
    if (e->ns < SPREAD_ROWS / 2) {
        ivf_est_free(e);
        return;
    }
    e->vec8 = ivf_bytes_make(e->vec, e->ns, dims);
    if (!ix->cent8) ix->cent8 = ivf_bytes_make(ix->cent, ix->nlist, dims);
    ivf_est_lists(ix);
    count_tail(ix, e, col);
    e->off = e->off2 = 1;
    if (ix->stride) measure_errors(ix, e, col);
    ix->est = e;
}

/* ---- a query ---- */

void ivf_est_lists(Ivf *ix) {
    int nl = ix->nlist, w = padded(nl);
    if (!ix->lstat) ix->lstat = xcalloc((size_t)NSTAT * (size_t)w, sizeof(float));
    float *s = ix->lstat;
    for (int c = 0; c < nl; c++) {
        const IvfList *L = &ix->lists[c];
        double rho = 1 - L->r2 / 2, e = L->r2;
        if (rho < 0) rho = 0;
        if (!ix->l2) e = 1 - rho * rho;
        double sd = 2 * sqrt(e > 1e-12 ? e : 1e-12);
        s[S_OFF * w + c] = ix->l2 ? ix->cnorm[c] + L->r2 : 2;
        s[S_SLOPE * w + c] = ix->l2 ? 2 : (float)(2 * rho);
        s[S_SD * w + c] = (float)sd;
        s[S_ISD * w + c] = (float)(1 / sd);
        s[S_IR2 * w + c] = 1 / (L->r2 > 1e-9f ? L->r2 : 1e-9f);
        s[S_ROWS * w + c] = (float)L->n;
    }
}

void ivf_est_begin(IvfEstQuery *s, const Ivf *ix, const float *qn, double qq, size_t k, const IvfMode *mode, Arena *a) {
    const IvfEst *e = ix->est;
    const int nl = ix->nlist, w = padded(nl);
    *s = (IvfEstQuery){.e = e, .nlist = nl, .k = (double)k, .limit = mode->miss * (double)k, .share = mode->share,
                       .miss = mode->miss, .rows = ix->lstat + S_ROWS * w};
    float *mem = arena_alloc(a, sizeof(float) * 7 * (size_t)w), *d = arena_alloc_raw(a, sizeof(float) * (size_t)(e->ns + 4));
    s->mid = mem, s->isd = mem + w, s->key = mem + 2 * w, s->left = mem + 3 * w;
    s->near = (int *)(void *)(mem + 4 * w), s->read = (int *)(void *)(mem + 5 * w);
    float *qc = s->qc = mem + 6 * w;
    if (ix->cent8 && e->vec8) {
        float step;
        const uint8_t *q8 = ivf_bytes_query(qn, ix->dims, a, &step);
        ivf_bytes_dots(ix->cent8, q8, step, a, qc);
        ivf_bytes_dots(e->vec8, q8, step, a, d);
    } else {
        ivf_center_dots(ix, qn, a, qc, NULL, NULL);
        ivf_dots(qn, e->vec, ix->dims, e->ns, d);
    }
    const float sv = (float)sqrt(spread(ix, e, qq, qc, d)), share = (float)mode->share, q2 = (float)qq,
                add = ix->l2 ? q2 : 0, *stat = ix->lstat;
    for (int c = 0; c + LANES <= nl; c += LANES) {
        const vf *t = (const vf *)(const void *)(stat + c);
#define STAT(i) (*(const vf *)(const void *)((const float *)(const void *)t + (size_t)(i) * (size_t)w))
        vf p = load(qc + c), cc = load(ix->cnorm + c);
        vf mid = STAT(S_OFF) - STAT(S_SLOPE) * p + add, ratio = (q2 + cc - 2 * p) * STAT(S_IR2);
        vi near;
        nearness(&ratio, &near);
        *(vf *)(void *)(s->mid + c) = mid;
        *(vf *)(void *)(s->isd + c) = STAT(S_ISD) / sv;
        *(vf *)(void *)(s->key + c) = mid - 2.5f * sv * STAT(S_SD); /* where its nearest rows are likely to be */
        *(vf *)(void *)(s->left + c) = STAT(S_ROWS) * share;
        *(vi *)(void *)(s->near + c) = near;
#undef STAT
    }
    for (int c = nl / LANES * LANES; c < nl; c++) {
        s->mid[c] = stat[S_OFF * w + c] - stat[S_SLOPE * w + c] * qc[c] + add;
        s->isd[c] = stat[S_ISD * w + c] / sv;
        s->key[c] = s->mid[c] - 2.5f * sv * stat[S_SD * w + c];
        s->left[c] = stat[S_ROWS * w + c] * share;
        s->near[c] = near_of(&ix->lists[c], q2 + ix->cnorm[c] - 2 * qc[c]);
    }
    for (int c = 0; c < nl; c++) {
        if (!ix->lists[c].n) s->key[c] = INFINITY;
    }
}

int ivf_argmin(const float *v, int n) {
    int at = 0, c = 0;
    float m = INFINITY;
    if (n >= 2 * LANES) {
        vf best = load(v);
        vi cur = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15}, idx = cur;
        for (c = LANES; c + LANES <= n; c += LANES) {
            vf x = load(v + c);
            cur += LANES;
            vi less = x < best;
            best = (vf)(((vi)x & less) | ((vi)best & ~less));
            idx = (cur & less) | (idx & ~less);
        }
        for (int i = 0; i < LANES; i++) {
            if (best[i] < m) m = best[i], at = idx[i];
        }
    }
    for (; c < n; c++) {
        if (v[c] < m) m = v[c], at = c;
    }
    return at;
}

int ivf_est_next(IvfEstQuery *s) {
    int c = ivf_argmin(s->key, s->nlist);
    if (s->key[c] == INFINITY) return -1;
    s->key[c] = INFINITY;
    s->left[c] = 0;
    s->read[s->nread++] = c;
    return c;
}

double ivf_est_errors(const IvfEstQuery *s, double *second) {
    double n = s->miss > 0.002 ? 3 : 4;
    *second = n * s->e->off2;
    return (n - 0.5) * s->e->off; /* (the first drops many rows, few of them near the limit) */
}

/* The rows (n per list) expected within D, at least; stops when that is
 * more than stop. */
static double within(const IvfEstQuery *s, const float *n, float D, double stop) {
    const float *tail = s->e->tail[0];
    float sum = 0;
    int c = 0;
    for (; c + LANES <= s->nlist && sum <= stop; c += LANES) {
        vf x = ((load(s->mid + c) - D) * load(s->isd + c) - Z0) * Z_STEPS;
        vi low = x > 0, high = x < IVF_TAIL - 1;
        x = (vf)((vi)x & low);
        vi at = __builtin_convertvector(x, vi); /* (beyond the table: any number, replaced here) */
        at = (at & high) | ((IVF_TAIL - 1) & ~high);
        at += *(const vi *)(const void *)(s->near + c) * IVF_TAIL;
        for (int i = 0; i < LANES; i++) sum += n[c + i] * tail[at[i]];
    }
    for (; c < s->nlist && sum <= stop; c++) sum += n[c] * tail_at(s->e, s->near[c], (s->mid[c] - D) * s->isd[c]);
    return sum;
}

static double limit_now(const IvfEstQuery *s, float D) {
    /* rows found against rows expected in the lists read: corrects the
     * estimate for this query (with 5 of each added, so that a few rows
     * more or less do not matter much) */
    double want = 5;
    for (int i = 0; i < s->nread; i++) {
        int c = s->read[i];
        want += s->rows[c] * s->share * tail_at(s->e, s->near[c], (s->mid[c] - D) * s->isd[c]);
    }
    double more = (s->k + 5) / want;
    if (more < 1) more = 1; /* (fewer than expected may be chance) */
    return s->limit / more;
}

bool ivf_est_enough(const IvfEstQuery *s, double D) {
    double limit = limit_now(s, (float)D);
    return within(s, s->left, (float)D, limit) <= limit;
}

size_t ivf_est_rows(const IvfEstQuery *s, double D) {
    /* where the k-th nearest row is likely to be: k rows expected within */
    float lo = 0, hi = (float)D;
    if (D == INFINITY) { /* (nothing known: where every list has rows) */
        hi = 0;
        for (int c = 0; c < s->nlist; c++) hi = s->mid[c] > hi ? s->mid[c] : hi;
    }
    const double k = s->k / s->share, limit = s->limit / s->share;
    if (within(s, s->rows, hi, k) > k) {
        for (int i = 0; i < 10; i++) {
            float mid = (lo + hi) / 2;
            if (within(s, s->rows, mid, k) > k) hi = mid;
            else lo = mid;
        }
    }
    double hits[IVF_TAIL] = {0}, rows[IVF_TAIL] = {0}, sum = 0, all = 0;
    for (int c = 0; c < s->nlist; c++) {
        float z = (s->mid[c] - hi) * s->isd[c], b = (z - Z0) * Z_STEPS;
        int at = b < 0 ? 0 : b >= IVF_TAIL ? IVF_TAIL - 1 : (int)b;
        hits[at] += s->rows[c] * tail_at(s->e, s->near[c], z);
        rows[at] += s->rows[c];
        all += s->rows[c];
    }
    for (int i = IVF_TAIL; i-- > 0;) { /* the least likely lists are left out */
        sum += hits[i];
        if (sum > limit) break;
        all -= rows[i];
    }
    return (size_t)(all > 0 ? all : 0);
}

void ivf_est_ready(Ivf *ix, int col) {
    if (ix->est_rows && ix->nent <= ix->est_rows + ix->est_rows / 4 && ix->nent >= ix->est_rows - ix->est_rows / 4) return;
    ivf_est_make(ix, col);
}
