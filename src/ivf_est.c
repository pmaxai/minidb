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

#include "threads.h"
#include "util.h"

enum {
    SPREAD_ROWS = 256, /* the sample that gives v */
    TAIL_ROWS = 4096,  /* rows and … */
    TAIL_QUERIES = 128, /* … queries the tail is counted on */
    TAIL_MIN = 30,     /* fewer rows than this in the rest: extrapolated */
    CLASS_MIN = 200    /* pairs of a row and a query that a tail needs */
};
enum { NEARS = 6 };
static const float near_edge[NEARS - 1] = {1.4f, 2, 2.8f, 4, 5.6f}; /* |q − c|² / the rows' mean of it */
#define Z0 (-4.0f)
#define Z_STEPS 16.0f /* per standard deviation */

struct IvfEst {
    int ns;
    float *vec;      /* ns × dims */
    uint16_t *vec16; /* the same in bf16, rows of dpad (NULL: no such kernel) */
    float *norm2;
    uint32_t *list;
    float tail[NEARS][IVF_TAIL]; /* share of rows at z ≥ Z0 + i / Z_STEPS */
};

void ivf_est_free(IvfEst *e) {
    if (!e) return;
    free(e->vec);
    free(e->vec16);
    free(e->norm2);
    free(e->list);
    free(e);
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

/* v for the query with these products q·c. */
static double spread(const Ivf *ix, const IvfEst *e, const float *qn, const uint16_t *qb, double qq, const float *qc,
                     Arena *a) {
    float *d = arena_alloc_raw(a, sizeof(float) * (size_t)(e->ns + 4));
    if (e->vec16 && qb) ivf_dots_bf16(qb, e->vec16, ix->dpad, e->ns, d);
    else ivf_dots(qn, e->vec, ix->dims, e->ns, d);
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
    int col;
    const float *q;   /* nq × dims */
    const float *qq;  /* |q|² */
    const float *qc;  /* nq × nlist */
    const float *isv; /* 1/√v per query */
    int nq;
    size_t lo, hi, rows; /* rows lo … hi of rows, spread over the table */
    uint64_t hist[NEARS][IVF_TAIL + 1]; /* by z, below Z0 first */
} TailJob;

static void *tail_run(void *arg) {
    TailJob *j = arg;
    const Ivf *ix = j->ix;
    uint32_t dims = ix->dims;
    float *x = xmalloc(sizeof(float) * (dims + 1)), *d = xmalloc(sizeof(float) * (size_t)(j->nq + 4));
    for (size_t i = j->lo; i < j->hi; i++) {
        const IvfEntry *en = &ix->ent[i * ix->nent / j->rows];
        if (en->list == UINT32_MAX || !ivf_row_vec(en->row, j->col, dims, ix->l2, x)) continue;
        const IvfList *L = &ix->lists[en->list];
        double cc = ix->cnorm[en->list], xx = ivf_dotf(x, x, dims);
        ivf_dots(x, j->q, dims, j->nq, d);
        for (int q = 0; q < j->nq; q++) {
            double mid, ise, qc = j->qc[(size_t)q * (size_t)ix->nlist + en->list];
            list_mid(ix, L, j->qq[q], cc, qc, &mid, &ise);
            float z = (float)((mid - (j->qq[q] + xx - 2.0 * d[q])) * ise * j->isv[q]), b = (z - Z0) * Z_STEPS;
            j->hist[near_of(L, j->qq[q] + cc - 2 * qc)][b < 0 ? 0 : b >= IVF_TAIL ? IVF_TAIL : (int)b + 1]++;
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
    uint32_t dims = ix->dims;
    size_t nl = (size_t)ix->nlist;
    float *q = xmalloc(sizeof(float) * TAIL_QUERIES * dims), *qc = xmalloc(sizeof(float) * TAIL_QUERIES * nl + 16);
    float qq[TAIL_QUERIES], isv[TAIL_QUERIES];
    int nq = 0;
    Arena a;
    arena_init(&a, 64 * 1024);
    for (size_t i = 0; i < TAIL_QUERIES; i++) { /* (not the rows counted: between them) */
        const IvfEntry *en = &ix->ent[(i * 2 + 1) * ix->nent / (2 * TAIL_QUERIES)];
        float *x = q + (size_t)nq * dims, *c = qc + (size_t)nq * nl;
        if (en->list == UINT32_MAX || !ivf_row_vec(en->row, col, dims, ix->l2, x)) continue;
        qq[nq] = ivf_dotf(x, x, dims);
        const uint16_t *qb = ivf_center_dots(ix, x, &a, c, NULL, NULL);
        isv[nq] = (float)(1 / sqrt(spread(ix, e, x, qb, qq[nq], c, &a)));
        nq++;
        arena_reset(&a);
    }
    arena_free(&a);
    size_t rows = ix->nent < TAIL_ROWS ? ix->nent : TAIL_ROWS;
    int nt = threads_max();
    if (nt > 8) nt = 8;
    TailJob *jobs = xcalloc((size_t)nt, sizeof *jobs);
    for (int k = 0; k < nt; k++) {
        jobs[k] = (TailJob){.ix = ix, .e = e, .col = col, .q = q, .qq = qq, .qc = qc, .isv = isv, .nq = nq, .rows = rows,
                            .lo = rows * (size_t)k / (size_t)nt, .hi = rows * (size_t)(k + 1) / (size_t)nt};
    }
    threads_run(jobs, sizeof *jobs, nt, tail_run);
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
    if (ix->cent16) {
        e->vec16 = xmalloc(sizeof(uint16_t) * (size_t)e->ns * ix->dpad);
        double err, norm;
        for (int i = 0; i < e->ns; i++)
            ivf_bf16_row(e->vec + (size_t)i * dims, dims, ix->dpad, e->vec16 + (size_t)i * ix->dpad, &err, &norm);
    }
    count_tail(ix, e, col);
    ix->est = e;
}

/* ---- a query ---- */

void ivf_est_begin(IvfEstQuery *s, const Ivf *ix, const float *qn, const uint16_t *qb, double qq, const float *qc,
                   size_t k, const IvfMode *mode, Arena *a) {
    const IvfEst *e = ix->est;
    s->e = e;
    s->k = (double)k;
    s->limit = mode->miss * (double)k;
    s->share = mode->share;
    s->miss = mode->miss;
    s->nlist = ix->nlist;
    s->nread = 0;
    s->read = arena_alloc_raw(a, sizeof(int) * (size_t)(ix->nlist + 1));
    s->list = arena_alloc_raw(a, sizeof(IvfEstList) * (size_t)(ix->nlist + 1));
    double sv = sqrt(spread(ix, e, qn, qb, qq, qc, a)), isv = 1 / sv;
    for (int c = 0; c < ix->nlist; c++) {
        const IvfList *L = &ix->lists[c];
        double mid, ise;
        list_mid(ix, L, qq, ix->cnorm[c], qc[c], &mid, &ise);
        s->list[c] = (IvfEstList){(float)mid, (float)(ise * isv), (float)(L->n * mode->share),
                                  near_of(L, qq + ix->cnorm[c] - 2.0 * qc[c])};
    }
}

double ivf_est_errors(const IvfEstQuery *s) { return s->miss >= 0.02 ? 2.5 : s->miss >= 0.004 ? 3 : 3.7; }

double ivf_est_key(const IvfEstQuery *s, int list) {
    const IvfEstList *l = &s->list[list];
    return l->mid - 2.5 / l->isd; /* where its nearest rows are likely to be */
}

void ivf_est_read(IvfEstQuery *s, int list) { s->read[s->nread++] = list; }

static double limit_now(const IvfEstQuery *s, float D) {
    /* rows found against rows expected in the lists read: corrects the
     * estimate for this query (with 5 of each added, so that a few rows
     * more or less do not matter much) */
    double want = 5;
    for (int i = 0; i < s->nread; i++) {
        const IvfEstList *l = &s->list[s->read[i]];
        want += l->n * tail_at(s->e, l->near, (l->mid - D) * l->isd);
    }
    double more = (s->k + 5) / want;
    if (more < 0.5) more = 0.5;
    return s->limit / more;
}

bool ivf_est_enough(const IvfEstQuery *s, const IvfOrder *ord, int nord, double D) {
    double limit = limit_now(s, (float)D), sum = 0;
    for (int i = 0; i < nord; i++) {
        const IvfEstList *l = &s->list[ord[i].list];
        sum += l->n * tail_at(s->e, l->near, (l->mid - (float)D) * l->isd);
        if (sum > limit) return false;
    }
    return true;
}

/* The rows expected within D in all lists. */
static double within(const IvfEstQuery *s, float D) {
    double sum = 0;
    for (int c = 0; c < s->nlist; c++) {
        const IvfEstList *l = &s->list[c];
        sum += l->n * tail_at(s->e, l->near, (l->mid - D) * l->isd);
    }
    return sum;
}

size_t ivf_est_rows(const IvfEstQuery *s, double D) {
    /* where the k-th nearest row is likely to be: k rows expected within */
    float lo = 0, hi = (float)D;
    if (within(s, hi) > s->k) {
        for (int i = 0; i < 10; i++) {
            float mid = (lo + hi) / 2;
            if (within(s, mid) > s->k) hi = mid;
            else lo = mid;
        }
    }
    double hits[IVF_TAIL] = {0}, rows[IVF_TAIL] = {0}, sum = 0, all = 0;
    for (int c = 0; c < s->nlist; c++) {
        const IvfEstList *l = &s->list[c];
        float z = (l->mid - hi) * l->isd, b = (z - Z0) * Z_STEPS;
        int at = b < 0 ? 0 : b >= IVF_TAIL ? IVF_TAIL - 1 : (int)b;
        hits[at] += l->n * tail_at(s->e, l->near, z);
        rows[at] += l->n;
        all += l->n;
    }
    for (int i = IVF_TAIL; i-- > 0;) { /* the least likely lists are left out */
        sum += hits[i];
        if (sum > s->limit) break;
        all -= rows[i];
    }
    return (size_t)(all > 0 ? all / s->share : 0);
}

void ivf_est_ready(Ivf *ix, int col) {
    if (ix->est_rows && ix->nent <= ix->est_rows + ix->est_rows / 4 && ix->nent >= ix->est_rows - ix->est_rows / 4) return;
    ivf_est_make(ix, col);
}
