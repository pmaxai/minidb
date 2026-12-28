/* Method ivf_est: the statistics (see ivf_est.c), made when an index is
 * built and again when it has grown or shrunk by a quarter; the lists'
 * means are kept up to date in between. */
#include "ivf_est.h"

#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#include "amx.h"
#include "distance.h"
#include "threads.h"
#include "util.h"

enum {
    TAIL_ROWS = 4096,  /* rows and … */
    TAIL_QUERIES = 128, /* … queries the tail is counted on */
    KIN_QUERIES = 128,  /* queries between two of these */
    ALL_QUERIES = TAIL_QUERIES + KIN_QUERIES,
    TAIL_MIN = 30,     /* fewer rows than this in the rest: extrapolated */
    CLASS_MIN = 200,   /* pairs of a row and a query that a tail needs */
    LIST_MIN = 16,     /* rows of shorter lists are nearer to their own mean than others */
    BLOCK = 64,        /* rows multiplied at a time */
    MEAN_ROWS = 32     /* rows of a list that give its mean */
};
static bool (*stop_fn)(void *);
static void *stop_ud;
static int stop_hit;
static pthread_mutex_t stop_mu = PTHREAD_MUTEX_INITIALIZER; /* one thread asks at a time */

void ivf_stop_set(bool (*stop)(void *), void *ud) {
    stop_ud = ud;
    __atomic_store_n(&stop_hit, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&stop_fn, stop, __ATOMIC_RELEASE);
}

bool ivf_stop_asked(void) {
    bool (*fn)(void *) = __atomic_load_n(&stop_fn, __ATOMIC_ACQUIRE);
    if (!fn) return false;
    if (__atomic_load_n(&stop_hit, __ATOMIC_RELAXED)) return true;
    if (pthread_mutex_trylock(&stop_mu) != 0) return false;
    const bool hit = fn(stop_ud);
    pthread_mutex_unlock(&stop_mu);
    if (hit) __atomic_store_n(&stop_hit, 1, __ATOMIC_RELAXED);
    return hit;
}

void ivf_est_free(IvfEst *e) {
    if (!e) return;
    free(e->mean);
    free(e->mm);
    free(e->apart);
    free(e->way);
    ivf_bytes_free(e->mean8);
    free(e->stat);
    free(e->vec);
    ivf_bytes_free(e->vec8);
    free(e->rel);
    ivf_bytes_free(e->rel8);
    free(e->norm2);
    free(e->list);
    est_groups_free(e->grp);
    free(e);
}

/* ---- the lists' means ---- */

/* The products of list c's mean after that changed. */
static void mean_changed(const Ivf *ix, IvfEst *e, int c) {
    const uint32_t d = ix->dims;
    const float *m = e->mean + (size_t)c * d, *cent = ix->rel + (size_t)c * d;
    float mm = 0, apart = 0;
    for (uint32_t i = 0; i < d; i++) {
        float x = m[i] - cent[i];
        mm += m[i] * m[i], apart += x * x;
    }
    e->mm[c] = mm;
    e->apart[c] = apart;
    if (!e->way) return;
    const size_t w = (size_t)est_padded(ix->nlist);
    double from = 0, len = 0, both = 0;
    for (uint32_t i = 0; i < d; i++) {
        const double f = ix->from[i], x = m[i] + f, y = cent[i] + f;
        from += x * f, len += x * x, both += x * y;
    }
    len = sqrt(len > 1e-30 ? len : 1e-30);
    const double cosine = both / (len * sqrt((double)ix->cnorm[c] + 1e-30)), c1 = cosine < 1 ? cosine : 1;
    e->way[W_FROM * w + (size_t)c] = (float)from;
    e->way[W_INV * w + (size_t)c] = (float)(1 / len);
    e->way[W_COS * w + (size_t)c] = (float)c1;
    e->way[W_SIN * w + (size_t)c] = (float)sqrt(1 - c1 * c1);
}

typedef struct MeanJob {
    const Ivf *ix;
    IvfEst *e;
    int col, from, to; /* lists */
} MeanJob;

/* The mean of a list's rows, from some of them: they shift it away from
 * where it is if the rows are all around the centroid c only as far as
 * they differ from that by more than so few rows would by chance (as James
 * and Stein do it). For cosine c has unit length, but the mean of unit
 * vectors is shorter: its part along c is 1 − |x − c|² / 2 on average. */
static void *means_run(void *arg) {
    MeanJob *j = arg;
    const Ivf *ix = j->ix;
    const uint32_t d = ix->dims;
    float *x = xmalloc(sizeof(float) * (d + 1));
    for (int c = j->from; c < j->to; c++) {
        if (!(c & 7) && ivf_stop_asked()) break;
        const IvfList *L = &ix->lists[c];
        float *m = j->e->mean + (size_t)c * d;
        const float *cent = ix->cent + (size_t)c * d;
        const uint32_t s = L->n < MEAN_ROWS ? L->n : MEAN_ROWS;
        const float along = ix->l2 ? 1 : L->r2 < 2 ? 1 - L->r2 / 2 : 0;
        uint32_t got = 0;
        memset(m, 0, sizeof(float) * d);
        for (uint32_t i = 0; i < s; i++) {
#define MEMBER(i) (&ix->ent[L->ent[(uint64_t)(i) * L->n / s]])
            if (i + 6 < s) __builtin_prefetch(MEMBER(i + 6)->row);
            if (i + 3 < s) {
                const Value *v = &MEMBER(i + 3)->row->vals[j->col];
                for (uint32_t o = 0; v->type == VT_VECTOR && o < d * 4; o += 64) __builtin_prefetch((const char *)v->u.v + o);
            }
            if (!ivf_row_vec(MEMBER(i)->row, j->col, d, ix->l2, x)) continue;
            for (uint32_t k = 0; k < d; k++) m[k] += x[k] - along * cent[k];
            got++;
#undef MEMBER
        }
        float apart = ivf_dotf(m, m, d) / ((float)got * (float)got + 1e-30f), f = got ? 1 / (float)got : 0;
        if (got < L->n && apart > 0) {
            float chance = L->r2 / (float)got * (1 - (float)got / (float)L->n);
            f *= chance < apart ? 1 - chance / apart : 0;
        }
        for (uint32_t k = 0; k < d; k++) m[k] = m[k] * f + (along * cent[k] - ix->from[k]);
        mean_changed(ix, j->e, c);
    }
    free(x);
    return NULL;
}

static void make_means(const Ivf *ix, IvfEst *e, int col) {
    int nt = threads_max();
    if (nt > 8) nt = 8;
    if (nt > ix->nlist / 32) nt = ix->nlist / 32 + 1;
    MeanJob jobs[8];
    for (int k = 0; k < nt; k++) jobs[k] = (MeanJob){ix, e, col, ix->nlist * k / nt, ix->nlist * (k + 1) / nt};
    threads_run(jobs, sizeof *jobs, nt, means_run);
    if (ivf_stop_asked()) return; /* (some means were not made: the caller throws all away) */
    e->mean8 = ivf_bytes_make(e->mean, ix->nlist, ix->dims, false);
}

int ivf_sample_mode(void) {
    static int mode = -1; /* (read once; the same for every index and thread) */
    int m = __atomic_load_n(&mode, __ATOMIC_RELAXED);
    if (m < 0) {
        const char *env = getenv("MINIDB_IVF_SAMPLE");
        m = !env ? 0 : strcmp(env, "lists") == 0 ? 1 : strcmp(env, "ab") == 0 ? 2 : 0;
        __atomic_store_n(&mode, m, __ATOMIC_RELAXED);
    }
    return m;
}

/* Sample row i less the mean of its list, as it is now. */
static void sample_rel(IvfEst *e, int i) {
    const uint32_t d = e->dims;
    const float *x = e->vec + (size_t)i * d, *m = e->mean + (size_t)e->list[i] * d;
    float *r = e->rel + (size_t)i * d;
    for (uint32_t k = 0; k < d; k++) r[k] = x[k] - m[k];
    if (e->rel8) ivf_bytes_set(e->rel8, i, r);
}

void ivf_est_added(Ivf *ix, int col, const uint32_t *todo, size_t n) {
    IvfEst *e = ix->est;
    if (!e || !n) return;
    const uint32_t d = ix->dims;
    float *x = xmalloc(sizeof(float) * (d + 1));
    bool *touched = xcalloc((size_t)ix->nlist + 1, sizeof *touched);
    uint32_t *more = xcalloc((size_t)ix->nlist + 1, sizeof *more); /* rows of todo not in the mean yet */
    for (size_t i = 0; i < n; i++) {
        if (ix->ent[todo[i]].list != UINT32_MAX) more[ix->ent[todo[i]].list]++;
    }
    for (size_t i = 0; i < n; i++) {
        const IvfEntry *en = &ix->ent[todo[i]];
        if (en->list == UINT32_MAX) continue;
        const uint32_t rows = ix->lists[en->list].n - --more[en->list];
        if (!ivf_row_vec(en->row, col, d, ix->l2, x)) continue;
        float *m = e->mean + (size_t)en->list * d;
        const float f = 1 / (float)(rows ? rows : 1);
        for (uint32_t k = 0; k < d; k++) m[k] += (x[k] - ix->from[k] - m[k]) * f;
        touched[en->list] = true;
    }
    for (int c = 0; c < ix->nlist; c++) {
        if (!touched[c]) continue;
        mean_changed(ix, e, c);
        if (e->mean8) ivf_bytes_set(e->mean8, c, e->mean + (size_t)c * d);
        est_groups_moved(ix, c);
    }
    for (int i = 0; e->rel && i < e->ns; i++) {
        if (touched[e->list[i]]) sample_rel(e, i);
    }
    free(more);
    free(touched);
    free(x);
}

void ivf_est_lists(Ivf *ix) {
    IvfEst *e = ix->est;
    if (!e) return;
    const int nl = ix->nlist, w = est_padded(nl);
    float *s = e->stat;
    for (int c = 0; c < nl; c++) {
        const IvfList *L = &ix->lists[c];
        const float v = L->r2 - e->apart[c] > L->r2 / 16 ? L->r2 - e->apart[c] : L->r2 / 16, E = v > 1e-12f ? v : 1e-12f;
        const float sd = 2 * sqrtf(E);
        s[S_OFF * w + c] = E + e->mm[c];
        s[S_SD * w + c] = sd;
        s[S_ISD * w + c] = 1 / sd;
        s[S_IE * w + c] = 1 / E;
        s[S_ROWS * w + c] = (float)L->n;
    }
    est_groups_stats(ix);
}

/* ---- the tail ---- */

typedef struct TailJob {
    const Ivf *ix;
    const IvfEst *e;
    int col, nq;
    const float *q;     /* nq × dims: TAIL_QUERIES, then KIN_QUERIES, from the mean of all rows like everything here */
    const AmxMat *tile; /* the same for AMX or AVX-512 BF16, else NULL */
    const float *qq;    /* |q|² (0: no query) */
    const float *isv;   /* 1/√v per query */
    float *qc;          /* nlist × nq: the queries' products with the lists' means */
    int from, to;       /* the means this job multiplies */
    size_t lo, hi, rows; /* its rows lo … hi of rows, spread over the table */
    uint64_t hist[NEARS][IVF_TAIL + 1]; /* by z, below Z0 first */
    float least[KIN_QUERIES]; /* the nearest of its rows: |x|² − 2 q·x */
} TailJob;

/* out[t · nq + i] = x_t · q_i for the T rows (of dims floats) at x. */
static void products(const TailJob *j, const float *x, int T, float *out) {
    static const float zero[ALL_QUERIES] = {0};
    if (j->tile) {
        uint16_t *xb = amx_act(j->tile, x, T);
        amx_linear(j->tile, xb, T, zero, 0, j->nq, out);
        free(xb);
        return;
    }
    for (int t = 0; t < T; t++) ivf_dots(x + (size_t)t * j->ix->dims, j->q, j->ix->dims, j->nq, out + (size_t)t * (size_t)j->nq);
}

static void *lists_run(void *arg) {
    TailJob *j = arg;
    for (int c = j->from; c < j->to; c += BLOCK) {
        if (ivf_stop_asked()) break;
        int T = j->to - c < BLOCK ? j->to - c : BLOCK;
        products(j, j->e->mean + (size_t)c * j->ix->dims, T, j->qc + (size_t)c * (size_t)j->nq);
    }
    return NULL;
}

/* 1/√v of every query, as ivf_est.c's spread() has it. */
static void spreads(const TailJob *j, float *isv) {
    const Ivf *ix = j->ix;
    const IvfEst *e = j->e;
    const size_t w = (size_t)est_padded(ix->nlist), nq = (size_t)j->nq;
    float *p = xmalloc(sizeof(float) * (size_t)e->ns * nq);
    products(j, e->vec, e->ns, p);
    double sum[ALL_QUERIES] = {0};
    for (size_t i = 0; i < (size_t)e->ns; i++) {
        const float *stat = e->stat + e->list[i], *qc = j->qc + e->list[i] * nq;
        for (size_t q = 0; q < nq; q++) {
            float z = (stat[S_OFF * w] - e->norm2[i] - 2 * qc[q] + 2 * p[i * nq + q]) * stat[S_ISD * w];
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
    const size_t w = (size_t)est_padded(ix->nlist), some = ivf_some(ix);
    float *x = xmalloc(sizeof(float) * BLOCK * dims + 1), *d = xmalloc(sizeof(float) * BLOCK * (size_t)j->nq);
    uint32_t list[BLOCK];
    for (size_t i = j->lo; i < j->hi;) {
        if (ivf_stop_asked()) break;
        int T = 0;
        for (; T < BLOCK && i < j->hi; i++) {
            const IvfEntry *en = &ix->ent[ivf_some_slot(ix, i * some / j->rows)];
            if (i + 6 < j->hi) __builtin_prefetch(ix->ent[ivf_some_slot(ix, (i + 6) * some / j->rows)].row);
            if (i + 3 < j->hi) { /* (rows all over memory) */
                const Value *v = &ix->ent[ivf_some_slot(ix, (i + 3) * some / j->rows)].row->vals[j->col];
                for (uint32_t o = 0; v->type == VT_VECTOR && o < dims * 4; o += 64) __builtin_prefetch((const char *)v->u.v + o);
            }
            if (en->list == UINT32_MAX || ix->lists[en->list].n < LIST_MIN) continue;
            if (!ivf_row_vec(en->row, j->col, dims, ix->l2, x + (size_t)T * dims)) continue;
            ivf_minus(x + (size_t)T * dims, ix->from, dims);
            list[T++] = en->list;
        }
        products(j, x, T, d);
        for (int t = 0; t < T; t++) {
            const float *stat = j->e->stat + list[t], *qc = j->qc + (size_t)list[t] * (size_t)j->nq;
            const float *xt = x + (size_t)t * dims, *dt = d + (size_t)t * (size_t)j->nq;
            const float xx = ivf_dotf(xt, xt, dims), off = stat[S_OFF * w] - xx, isd = stat[S_ISD * w], ie = stat[S_IE * w];
            const float mm = j->e->mm[list[t]];
            for (int q = 0; q < KIN_QUERIES; q++) {
                float to = xx - 2 * dt[TAIL_QUERIES + q];
                j->least[q] = to < j->least[q] ? to : j->least[q];
            }
            for (int q = 0; q < TAIL_QUERIES; q += LANES) {
                vf p = load(qc + q), qq = load(j->qq + q);
                vf z = (off - 2 * p + 2 * load(dt + q)) * isd * load(j->isv + q); /* (|q|² is in both distances) */
                vf at = (z - Z0) * Z_STEPS + 1;
                vf ratio = (qq + mm - 2 * p) * ie;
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

/* Queries half way between two rows a and b, and where these are (see
 * ivf_est.c kin_left): only those count that are nearer than any of the
 * rows of the jobs. */
static void kin_query(const Ivf *ix, const float *a, const float *b, float *q) {
    float len = 0;
    for (uint32_t i = 0; i < ix->dims; i++) {
        q[i] = (a[i] + b[i]) / 2 + ix->from[i];
        len += q[i] * q[i];
    }
    const float f = ix->l2 || len <= 0 ? 1 : 1 / sqrtf(len);
    for (uint32_t i = 0; i < ix->dims; i++) q[i] = q[i] * f - ix->from[i];
}

static uint32_t tail_query(const Ivf *ix, int i) { /* (+ 1: none of the rows counted) */
    return ivf_some_slot(ix, ((size_t)i * 2 + 1) * ivf_some(ix) / (2 * TAIL_QUERIES) + 1);
}

static void count_kin(const TailJob *j, IvfEst *e, const float *least) {
    const Ivf *ix = j->ix;
    const uint32_t d = ix->dims;
    const size_t w = (size_t)est_padded(ix->nlist);
    for (int i = 0; i < KIN_QUERIES; i++) {
        const int at = TAIL_QUERIES + i, own[2] = {i, (i + KIN_QUERIES / 2 + 1) % TAIL_QUERIES};
        const float *q = j->q + (size_t)at * d;
        if (j->qq[own[0]] <= 0 || j->qq[own[1]] <= 0) continue;
        float best = INFINITY, key[2] = {0}, z[2] = {0};
        for (int c = 0; c < ix->nlist; c++) {
            const float *s = e->stat + c;
            if (!ix->lists[c].n) continue;
            float mid = s[S_OFF * w] - 2 * j->qc[(size_t)c * (size_t)j->nq + (size_t)at], k = mid - 2.5f * s[S_SD * w] / j->isv[at];
            if (k < best) best = k;
            for (int o = 0; o < 2; o++) {
                if (ix->ent[tail_query(ix, own[o])].list != (uint32_t)c) continue;
                key[o] = k;
                z[o] = mid * s[S_ISD * w] * j->isv[at];
            }
        }
        for (int o = 0; o < 2; o++) {
            const float *x = j->q + (size_t)own[o] * d, *s = e->stat + ix->ent[tail_query(ix, own[o])].list;
            const float to = j->qq[own[o]] - 2 * ivf_dotf(x, q, d), isd = s[S_ISD * w] * j->isv[at];
            if (to >= least[i]) continue;
            float u = (key[o] - best) * isd * KIN_STEPS, zz = (z[o] - to * isd) * KIN_STEPS;
            e->kin[u > 0 ? u < KIN_U ? (int)u : KIN_U - 1 : 0][zz > 0 ? zz < KIN_Z ? (int)zz : KIN_Z - 1 : 0] += 0.5f / KIN_QUERIES;
        }
    }
    for (int u = KIN_U; u-- > 0;) { /* … at least so far and so near */
        for (int z = KIN_Z; z-- > 0;) {
            e->kin[u][z] += (u + 1 < KIN_U ? e->kin[u + 1][z] : 0) + (z + 1 < KIN_Z ? e->kin[u][z + 1] : 0) -
                            (u + 1 < KIN_U && z + 1 < KIN_Z ? e->kin[u + 1][z + 1] : 0);
        }
    }
}

static void count_tail(const Ivf *ix, IvfEst *e, int col) {
    const size_t nl = (size_t)ix->nlist, rows = ivf_some(ix) < TAIL_ROWS ? ivf_some(ix) : TAIL_ROWS;
    const uint32_t d = ix->dims;
    float *q = xcalloc((size_t)ALL_QUERIES * d, sizeof(float)), *qc = xcalloc(ALL_QUERIES * nl, sizeof(float));
    float qq[ALL_QUERIES] = {0}, isv[ALL_QUERIES] = {0};
    for (int i = 0; i < TAIL_QUERIES; i++) {
        const IvfEntry *en = &ix->ent[tail_query(ix, i)];
        float *x = q + (size_t)i * d;
        if (en->list != UINT32_MAX && ivf_row_vec(en->row, col, d, ix->l2, x)) {
            ivf_minus(x, ix->from, d);
            qq[i] = ivf_dotf(x, x, d);
        } else {
            memset(x, 0, sizeof(float) * d);
        }
    }
    for (int i = 0; i < KIN_QUERIES; i++) {
        kin_query(ix, q + (size_t)i * d, q + (size_t)((i + KIN_QUERIES / 2 + 1) % TAIL_QUERIES) * d, q + (size_t)(TAIL_QUERIES + i) * d);
    }
    AmxMat *tile = amx_ready() ? amx_pack(q, ALL_QUERIES, (int)d) : NULL;
    int nt = threads_max();
    if (nt > 8) nt = 8;
    TailJob *jobs = xcalloc((size_t)nt, sizeof *jobs);
    for (int k = 0; k < nt; k++) {
        jobs[k] = (TailJob){.ix = ix, .e = e, .col = col, .nq = ALL_QUERIES, .q = q, .tile = tile, .qq = qq, .isv = isv,
                            .qc = qc, .from = ix->nlist * k / nt, .to = ix->nlist * (k + 1) / nt, .rows = rows,
                            .lo = rows * (size_t)k / (size_t)nt, .hi = rows * (size_t)(k + 1) / (size_t)nt};
        for (int i = 0; i < KIN_QUERIES; i++) jobs[k].least[i] = INFINITY;
    }
    threads_run(jobs, sizeof *jobs, nt, lists_run);
    spreads(jobs, isv);
    threads_run(jobs, sizeof *jobs, nt, tail_run);
    amx_free(tile);
    for (int k = 1; k < nt; k++) {
        for (int i = 0; i < KIN_QUERIES; i++) jobs[0].least[i] = fminf(jobs[0].least[i], jobs[k].least[i]);
    }
    count_kin(jobs, e, jobs[0].least);
    double hist[IVF_TAIL + 1] = {0};
    for (int near = 0; near < NEARS; near++) {
        double n = 0;
        for (int i = 0; i <= IVF_TAIL; i++) {
            for (int k = 0; k < nt; k++) hist[i] += (double)jobs[k].hist[near][i];
            n += hist[i];
        }
        float *tail = e->tail[near];
        tail_from(hist, tail);
        if (n >= CLASS_MIN) {
            memset(hist, 0, sizeof hist);
            continue;
        }
        /* few pairs (counted with the next ones, too): like the queries a
         * bit nearer, or as if the rows lay around the mean at random */
        for (int i = 0; i < IVF_TAIL; i++) {
            float random = (float)(0.5 * erfc((Z0 + i / Z_STEPS) / sqrt(2)));
            tail[i] = near && e->tail[near - 1][i] > random ? e->tail[near - 1][i] : random;
        }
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
        if (ivf_stop_asked()) break;
        const uint32_t at = ivf_some_slot(ix, (i * 2 + 1) * ivf_some(ix) / (2 * QUERIES)), l = ix->ent[at].list;
        if (l == UINT32_MAX || !ivf_row_vec(ix->ent[at].row, col, dims, ix->l2, q)) continue;
        const IvfList *L = &ix->lists[l];
        double d2 = pow(distance_l2(q, ix->cent + (size_t)l * dims, dims), 2);
        ivf_minus(q, ix->from, dims);
        double qq = ivf_dotf(q, q, dims), p = ivf_dotf(q, ix->rel + (size_t)l * dims, dims);
        BitQuery b;
        arena_reset(&a);
        bits_query(&b, q, dims, &a);
        for (uint32_t k = 0; k < MEMBERS && k < L->n; k++) {
            uint32_t m = (uint32_t)((uint64_t)k * L->n / MEMBERS), other = L->ent[m];
            if (L->n < MEMBERS) m = k, other = L->ent[k];
            if (other == at || !ivf_row_vec(ix->ent[other].row, col, dims, ix->l2, x)) continue;
            ivf_minus(x, ix->from, dims);
            double t = pow(distance_l2(x, q, dims), 2) / 2;
            uint32_t pick;
            float est, low, err2;
            const uint8_t *code = L->bits + (size_t)m * ix->stride, *code2 = L->bits2 + (size_t)m * ix->stride2;
            bits_scan(&b, code, 1, (float)(qq / 2 - p), 1, INFINITY, &pick, &est, &low);
            double est2 = bits_refine(&b, code, code2, (float)(qq / 2 - p), &err2);
            /* (what rounding does to numbers this large is allowed for apart) */
            double err = (est - low) * sqrt(d2 + b.round) + ivf_d2_error(qq, ix->rnorm[l]),
                   e2 = err2 * sqrt(d2 + b.round2) + ivf_d2_error(qq, ix->rnorm[l]);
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
    ivf_pack(ix);
    ix->est_rows = ix->slots.n;
    if (ix->nodd || ivf_some(ix) < IVF_EST_ROWS) return;
    const uint32_t dims = ix->dims;
    const size_t nl = (size_t)ix->nlist, w = (size_t)est_padded(ix->nlist);
    IvfEst *e = xcalloc(1, sizeof *e);
    e->nlist = ix->nlist;
    e->dims = dims;
    e->mean = xmalloc(sizeof(float) * nl * dims + 1);
    e->mm = xcalloc(w, sizeof(float));
    e->apart = xcalloc(w, sizeof(float));
    if (!ix->l2) e->way = xcalloc(NWAY * w, sizeof(float));
    e->stat = xcalloc(NSTAT * w, sizeof(float));
    make_means(ix, e, col);
    if (ivf_stop_asked()) {
        ivf_est_free(e);
        ix->est_rows = 0; /* (not tried) */
        return;
    }
    e->vec = xcalloc((size_t)SPREAD_ROWS * dims + 1, sizeof(float));
    e->norm2 = xcalloc(SPREAD_ROWS, sizeof(float));
    e->list = xcalloc(SPREAD_ROWS, sizeof(uint32_t));
    for (size_t i = 0; i < SPREAD_ROWS; i++) {
        const IvfEntry *en = &ix->ent[ivf_some_slot(ix, i * ivf_some(ix) / SPREAD_ROWS)];
        float *x = e->vec + (size_t)e->ns * dims;
        if (en->list == UINT32_MAX || !ivf_row_vec(en->row, col, dims, ix->l2, x)) continue;
        ivf_minus(x, ix->from, dims);
        e->norm2[e->ns] = ivf_dotf(x, x, dims);
        e->list[e->ns++] = en->list;
    }
    if (e->ns < SPREAD_ROWS / 2) {
        ivf_est_free(e);
        return;
    }
    e->vec8 = ivf_bytes_make(e->vec, SPREAD_ROWS, dims, false);
    if (ivf_sample_mode() != 1) {
        e->rel = xcalloc((size_t)SPREAD_ROWS * dims + 1, sizeof(float));
        e->rel8 = ivf_bytes_make(e->rel, SPREAD_ROWS, dims, false); /* (rows set here:) */
        for (int i = 0; i < e->ns; i++) sample_rel(e, i);
    }
    ix->est = e;
    ivf_est_lists(ix);
    count_tail(ix, e, col);
    e->off = e->off2 = 1;
    if (ix->stride) measure_errors(ix, e, col);
    if (!ivf_stop_asked()) ivf_est_groups(ix);
    if (ivf_stop_asked()) { /* (numbers of a part of the rows: none) */
        ivf_est_free(ix->est);
        ix->est = NULL;
        ix->est_rows = 0;
    }
}

void ivf_est_ready(Ivf *ix, int col) {
    const size_t n = ix->slots.live;
    if (ix->est_rows && n <= ix->est_rows + ix->est_rows / 4 && n >= ix->est_rows - ix->est_rows / 4) return;
    ivf_est_make(ix, col);
}
