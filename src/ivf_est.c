/* Method ivf_est: when to stop reading lists (see ivf_int.h, "The
 * estimate").
 *
 * A bound says how near a list's rows can be at most; here statistics say
 * how many of them are likely to be nearer than the k-th best so far. In
 * the squared distance D of the vectors as the index sees them, the rows
 * of list L are spread around mid(L) = |q − m|² + E with the standard
 * deviation 2·√(E·v): m = the mean of the rows, E = their mean squared
 * distance from it, v = the share of E that lies in the direction of the
 * query. v is measured per query on a fixed sample of rows of all
 * lists. How often a row is z standard deviations nearer than mid(L) was
 * counted at the build with rows as queries (tail): real embeddings have
 * many more such rows than the normal distribution. It is counted apart
 * by how near the query is to the list: near ones see the shape
 * of the list. */
#include "ivf_est.h"

#include <math.h>
#include <stdlib.h>

#include "distance.h"
#include "util.h"

static inline float tail_at(const IvfEst *e, int near, float z) {
    float x = (z - Z0) * Z_STEPS;
    return x <= 0 ? 1.0f : e->tail[near][x < IVF_TAIL - 1 ? (int)x : IVF_TAIL - 1];
}

/* v from the products d of the query with the sample rows, qc those with
 * the lists' means. */
static double spread(const IvfEst *e, const float *qc, const float *d) {
    const size_t w = (size_t)est_padded(e->nlist);
    double sum = 0;
    for (int i = 0; i < e->ns; i++) { /* (|q|² is in both distances) */
        const float *s = e->stat + e->list[i];
        double z = ((double)s[S_OFF * w] - 2.0 * qc[e->list[i]] - e->norm2[i] + 2.0 * d[i]) * s[S_ISD * w];
        sum += z * z;
    }
    double v = sum / e->ns;
    return v > 1e-12 ? v : 1e-12;
}

/* The products qc[c] = q · mean of list c through the groups (IvfEst.ng):
 * exact (in 8 bits with q8, else floats) for the lists of the query's
 * nearest groups; for the others the largest a list of the group can have,
 * from the least distance (|q − m|² = qq + |m|² − 2 q·m). False: no groups
 * (or MINIDB_IVF_GROUPS=0). */
static bool groups_dots(const IvfEst *e, const float *q, float qq, const uint8_t *q8, float step, Arena *a, float *qc) {
    enum { NEAREST = 12 };
    static int on = -1;
    if (on < 0) on = !getenv("MINIDB_IVF_GROUPS") || atoi(getenv("MINIDB_IVF_GROUPS")) != 0;
    if (!e->ng || !on) return false;
    const int ng = e->ng;
    float *gd = arena_alloc_raw(a, sizeof(float) * (size_t)(ng + 4));
    ivf_dots(q, e->gmean, e->dims, ng, gd);
    int top[NEAREST], nt = 0;
    for (int g = 0; g < ng; g++) {
        gd[g] = qq + e->gnorm[g] - 2 * gd[g];
        if (nt < NEAREST) {
            top[nt++] = g;
            continue;
        }
        int w = 0;
        for (int i = 1; i < NEAREST; i++) w = gd[top[i]] > gd[top[w]] ? i : w;
        if (gd[g] < gd[top[w]]) top[w] = g;
    }
    bool *near = arena_alloc(a, sizeof(bool) * (size_t)(ng + 1));
    uint32_t *rows = arena_alloc_raw(a, sizeof(uint32_t) * (size_t)(e->nlist + 1));
    int n = 0;
    for (int i = 0; i < nt; i++) {
        near[top[i]] = true;
        for (uint32_t j = e->gstart[top[i]]; j < e->gstart[top[i] + 1]; j++) rows[n++] = e->gmem[j];
    }
    if (q8) {
        ivf_bytes_dots_some(e->mean8, q8, step, rows, n, a, qc);
    } else {
        for (int j = 0; j < n; j++) qc[rows[j]] = ivf_dotf(q, e->mean + (size_t)rows[j] * e->dims, e->dims);
    }
    static int bound = -1;
    if (bound < 0) bound = getenv("MINIDB_IVF_GBOUND") != NULL;
    for (int g = 0; g < ng; g++) {
        if (near[g]) continue;
        float dist = sqrtf(gd[g] > 0 ? gd[g] : 0) - e->grad[g], lb = dist > 0 ? dist * dist : 0;
        for (uint32_t j = e->gstart[g]; j < e->gstart[g + 1]; j++) {
            uint32_t c = e->gmem[j];
            /* expected: |q − m|² ≈ |q − g|² + |m − g|² (the cross term
             * averages out); or the bound */
            float d2 = bound ? lb : gd[g] + e->gr2[c];
            qc[c] = (qq + e->mm[c] - d2) / 2;
        }
    }
    return true;
}

void ivf_est_begin(IvfEstQuery *s, const IvfEst *e, const float *q, double q2, size_t k, const IvfMode *mode, Arena *a) {
    const int nl = e->nlist, w = est_padded(nl);
    const float *stat = e->stat;
    *s = (IvfEstQuery){.e = e, .nlist = nl, .k = (double)k, .limit = mode->miss * (double)k, .share = mode->share,
                       .miss = mode->miss, .kept = 1, .rows = stat + S_ROWS * w};
    float *mem = arena_alloc(a, sizeof(float) * 7 * (size_t)w), *d = arena_alloc_raw(a, sizeof(float) * (SPREAD_ROWS + 4));
    s->mid = mem, s->isd = mem + w, s->key = mem + 2 * w, s->left = mem + 3 * w;
    s->near = (int *)(void *)(mem + 4 * w), s->read = (int *)(void *)(mem + 5 * w);
    float *qc = mem + 6 * w;
    const float qq = (float)q2;
    if (e->mean8 && e->vec8) {
        float step;
        const uint8_t *q8 = ivf_bytes_query(q, e->dims, a, &step);
        if (!groups_dots(e, q, qq, q8, step, a, qc)) ivf_bytes_dots(e->mean8, q8, step, a, qc);
        ivf_bytes_dots(e->vec8, q8, step, a, d);
    } else {
        if (!groups_dots(e, q, qq, NULL, 0, a, qc)) ivf_dots(q, e->mean, e->dims, nl, qc);
        ivf_dots(q, e->vec, e->dims, e->ns, d);
    }
    const float sv = (float)sqrt(spread(e, qc, d)), share = (float)mode->share;
    for (int c = 0; c < nl; c += LANES) { /* (all arrays are padded) */
#define STAT(i) load(stat + (size_t)(i) * (size_t)w + c)
        vf p = load(qc + c), ratio = (qq + load(e->mm + c) - 2 * p) * STAT(S_IE), mid = qq + STAT(S_OFF) - 2 * p;
        vi near;
        nearness(&ratio, &near);
        *(vf *)(void *)(s->mid + c) = mid;
        *(vf *)(void *)(s->isd + c) = STAT(S_ISD) / sv;
        *(vf *)(void *)(s->key + c) = mid - 2.5f * sv * STAT(S_SD); /* where its nearest rows are likely to be */
        *(vf *)(void *)(s->left + c) = STAT(S_ROWS) * share;
        *(vi *)(void *)(s->near + c) = near;
#undef STAT
    }
    for (int c = 0; c < nl; c++) {
        if (s->rows[c] <= 0) s->key[c] = INFINITY;
    }
    s->best = s->key[ivf_argmin(s->key, nl)];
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
    for (int c = 0; c < s->nlist && sum <= stop; c += LANES) { /* (all arrays are padded, with no rows) */
        vf x = ((load(s->mid + c) - D) * load(s->isd + c) - Z0) * Z_STEPS;
        vi low = x > 0, high = x < IVF_TAIL - 1;
        x = (vf)((vi)x & low);
        vi at = __builtin_convertvector(x, vi); /* (beyond the table: any number, replaced here) */
        at = (at & high) | ((IVF_TAIL - 1) & ~high);
        at += *(const vi *)(const void *)(s->near + c) * IVF_TAIL;
        for (int i = 0; i < LANES; i++) sum += n[c + i] * tail[at[i]];
    }
    return sum;
}

static double limit_now(const IvfEstQuery *s, float D) {
    /* rows found against rows expected in the lists read: corrects the
     * estimate for this query (with 5 of each added, so that a few rows
     * more or less do not matter much) */
    double want = 5;
    for (int i = 0; i < s->nread; i++) {
        int c = s->read[i];
        want += s->rows[c] * s->share * s->kept * tail_at(s->e, s->near[c], (s->mid[c] - D) * s->isd[c]);
    }
    double more = (s->k + 5) / want;
    if (more < 1) more = 1; /* (fewer than expected may be chance) */
    return s->limit / more;
}

/* A query may be made from one of the rows (a similar text, a copy with
 * some noise), which is then much nearer than the tails let expect. Where
 * would that row be? Counted at the build with queries half way between
 * two rows: how much farther than the best list its list looks, and how
 * much nearer it is than its list's others, in standard deviations. The
 * share of them that is still ahead when the next list is c, and nearer
 * than D: */
static float kin_left(const IvfEstQuery *s, int c, float D) {
    float u = (s->key[c] - s->best) * s->isd[c] * KIN_STEPS, z = (s->mid[c] - D) * s->isd[c] * KIN_STEPS;
    if (!(u < KIN_U && z < KIN_Z)) return 0;
    return s->e->kin[u > 0 ? (int)u : 0][z > 0 ? (int)z : 0];
}

bool ivf_est_enough(const IvfEstQuery *s, double D) {
    const int next = ivf_argmin(s->key, s->nlist);
    if (s->key[next] == INFINITY) return true;
    double limit = limit_now(s, (float)D);
    if (kin_left(s, next, (float)D) * s->share * s->kept > s->limit) return false;
    limit /= s->kept;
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

