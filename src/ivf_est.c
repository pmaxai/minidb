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
 * of the list.
 *
 * For cosine the bounds count as well once there are k rows: a list whose
 * rows all have a larger angle to the query than the k-th is left out for
 * sure (ivf_est_beyond), of which the statistics only say that it is likely. */
#include "ivf_est.h"

#include <math.h>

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

/* v from the products d of the query with the sample rows less their
 * lists' means: q·x − q·m in one, so the numbers of spread() up to what
 * the two 8-bit products were off (IvfEst.rel). */
static double spread_rel(const IvfEst *e, const float *d) {
    const size_t w = (size_t)est_padded(e->nlist);
    double sum = 0;
    for (int i = 0; i < e->ns; i++) {
        const float *s = e->stat + e->list[i];
        double z = ((double)s[S_OFF * w] - e->norm2[i] + 2.0 * d[i]) * s[S_ISD * w];
        sum += z * z;
    }
    double v = sum / e->ns;
    return v > 1e-12 ? v : 1e-12;
}

void est_fill_all(IvfEstQuery *s, const float *qc, float qq, float sv, float share) {
    const IvfEst *e = s->e;
    const int nl = e->nlist;
    const size_t w = (size_t)est_padded(nl);
    const float *stat = e->stat;
    for (int c = 0; c < nl; c += LANES) { /* (all arrays are padded) */
        est_numbers(qc + c, stat + S_OFF * w + c, stat + S_SD * w + c, stat + S_ISD * w + c, stat + S_IE * w + c,
                    stat + S_ROWS * w + c, e->mm + c, qq, sv, share, s->mid + c, s->isd + c, s->key + c, s->left + c,
                    s->near + c);
    }
    for (int c = 0; c < nl; c++) {
        if (s->rows[c] <= 0) s->key[c] = INFINITY;
    }
}

void ivf_est_begin(IvfEstQuery *s, const IvfEst *e, const float *q, double q2, size_t k, const IvfMode *mode, Arena *a,
                   const Ivf *ix, const float *qn, double nn) {
    const int nl = e->nlist, w = est_padded(nl);
    const float *stat = e->stat;
    *s = (IvfEstQuery){.e = e, .nlist = nl, .k = (double)k, .limit = mode->miss * (double)k, .share = mode->share,
                       .miss = mode->miss, .kept = 1, .rows = stat + S_ROWS * w};
    /* the spread from the sample rows relative to their lists' means, if
     * the estimate has them: no product with those means */
    const bool rel = e->rel && !ivf_sample_lists && (e->rel8 || !(e->mean8 && e->vec8));
    /* by groups of lists (ivf_est_groups.c): only the products the spread
     * needs now, those of a group's lists when it is opened */
    const bool tree = ix && ix->groups && e->grp && e->grp->of == ix->groups && !ivf_groups_skip &&
                      (rel || e->grp->lists_too) &&
                      !(mode->tests && mode->share < 0.02) /* (ivf_walk.c asks at once for what takes every list) */ &&
                      ivf_groups_pay(ix->groups, IVF_GROUPS_EST);
    /* (with groups nothing is read that was not written: no zeroes needed) */
    float *mem = tree ? arena_alloc_raw(a, sizeof(float) * 7 * (size_t)w) : arena_alloc(a, sizeof(float) * 7 * (size_t)w);
    float *d = arena_alloc_raw(a, sizeof(float) * (SPREAD_ROWS + 4));
    s->mid = mem, s->isd = mem + w, s->key = mem + 2 * w, s->left = mem + 3 * w;
    s->near = (int *)(void *)(mem + 4 * w), s->read = (int *)(void *)(mem + 5 * w);
    float *qc = mem + 6 * w;
    s->qc = qc;
    const float qq = (float)q2;
    const uint8_t *q8 = NULL;
    float step = 0;
    if (e->mean8 && e->vec8) {
        q8 = ivf_bytes_query(q, e->dims, a, &step);
        if (!tree) ivf_bytes_dots(e->mean8, q8, step, a, qc);
        else if (!rel) est_tree_sample(e, q, q8, step, qc, a);
        ivf_bytes_dots(rel ? e->rel8 : e->vec8, q8, step, a, d);
    } else {
        if (!tree) ivf_dots(q, e->mean, e->dims, nl, qc);
        else if (!rel) est_tree_sample(e, q, NULL, 0, qc, a);
        ivf_dots(q, rel ? e->rel : e->vec, e->dims, e->ns, d);
    }
    const float sv = (float)sqrt(rel ? spread_rel(e, d) : spread(e, qc, d)), share = (float)mode->share;
    if (tree) {
        est_tree_begin(s, ix, qn, nn, q, q8, step, qq, sv, qc, a);
        s->best = s->key[est_tree_key(s)];
        return;
    }
    est_fill_all(s, qc, qq, sv, share);
    s->best = s->key[ivf_argmin(s->key, nl)];
}

bool ivf_est_blurred(const IvfEst *e, double from2, double q2, double D) {
    if (!(D > 0)) return false; /* (rows like the query are all in one list) */
    const float *len = e->stat + S_OFF * est_padded(e->nlist);
    float most = 0;
    for (int c = 0; c < e->nlist; c++) most = len[c] > most ? len[c] : most;
    return D < 2 * ivf_d2_error(q2 + from2, (double)most + from2);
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

/* ivf_argmin(s->key, s->nlist) over the blocks the query's loops go over:
 * the same list, as the keys of the other blocks would be +∞. */
int est_least_key(const IvfEstQuery *s) {
    const uint64_t *mask = est_blocks(s);
    const float *v = s->key;
    const int n = s->nlist;
    if (!mask) return ivf_argmin(v, n);
    int at = 0;
    float m = INFINITY;
    const int full = n >= 2 * LANES ? n / LANES * LANES : 0; /* (as ivf_argmin: few lists one by one) */
    if (full) {
        vf best = (vf){0} + INFINITY;
        vi idx = {0};
        const vi lane = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
        for (int c = est_block_from(mask, 0, full); c < full; c = est_block_from(mask, c + LANES, full)) {
            vf x = load(v + c);
            vi less = x < best;
            best = (vf)(((vi)x & less) | ((vi)best & ~less));
            idx = ((lane + c) & less) | (idx & ~less);
        }
        for (int i = 0; i < LANES; i++) {
            if (best[i] < m) m = best[i], at = idx[i];
        }
    }
    for (int c = full; c < n; c++) { /* (+∞ unless their block is one of them) */
        if ((mask[c / LANES / 64] >> (c / LANES % 64) & 1) && v[c] < m) m = v[c], at = c;
    }
    return at;
}

int ivf_est_next(IvfEstQuery *s) {
    int c = s->tree ? est_tree_key(s) : est_least_key(s);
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
    const uint64_t *mask = est_blocks(s);
    const int nl = est_padded(s->nlist);
    float sum = 0;
    /* (all arrays are padded, with no rows; with groups: the blocks left out
     * hold no list that counts, ivf_est_groups.c) */
    for (int c = est_block_from(mask, 0, nl); c < nl && sum <= stop; c = est_block_from(mask, c + LANES, nl)) {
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

void ivf_est_beyond(IvfEstQuery *s, const Ivf *ix, double qf, double D, Arena *a) {
    const float *way = s->e->way, SLACK = 0.004f, BLUR = 0.01f; /* (products of 8 bits; a k-th distance by short codes, below 0 even) */
    const int nl = est_padded(s->nlist);
    if (!way || ix->flat || s->tree || D > 1.9) return;
    D = (D > 0 ? D : 0) * 1.01 + BLUR;
    if (!s->live) {
        const size_t words = (size_t)(nl / LANES / 64 + 1);
        s->live = arena_alloc_raw(a, sizeof *s->live * words);
        memset(s->live, 0xff, sizeof *s->live * words);
        for (int c = 0; c < s->nlist; c++) s->rows_all += s->rows[c];
    }
    /* farther than the angle of D from every row that is within the angle of
     * the list's radius from its centroid, itself that of W_COS from the mean:
     * the query's angle with the mean is above the sum of the three */
    const double cd = 1 - D / 2, sd = sqrt(1 - cd * cd);
    for (int c = est_block_from(s->live, 0, nl); c < nl; c = est_block_from(s->live, c + LANES, nl)) {
        const vf r = load(ix->rad + c), cr = 1 - r * r / 2, sr = r * load(ix->half + c), cw = load(way + W_COS * nl + c), sw = load(way + W_SIN * nl + c);
        const vf c2 = cr * cw - sr * sw, s2 = sr * cw + cr * sw, sum = c2 * (float)cd - s2 * (float)sd;
        const vf u = (load(s->qc + c) + (float)qf + load(way + W_FROM * nl + c)) * load(way + W_INV * nl + c);
        const vf none = (vf){0} + INFINITY, key = load(s->key + c);
        const vi far = (u < sum - SLACK) & (c2 > (float)-cd), some = ~far & (key < none); /* (the sum is an angle below 180°) */
        *(vf *)(void *)(s->key + c) = (vf)(((vi)none & far) | ((vi)key & ~far));
        *(vf *)(void *)(s->left + c) = (vf)((vi)load(s->left + c) & ~far);
        int n = 0;
        for (int i = 0; i < LANES; i++) n -= some[i];
        if (!n) s->live[c / LANES / 64] &= ~(1ull << (c / LANES % 64));
    }
}

bool ivf_est_enough(IvfEstQuery *s, double D) {
    int next;
    if (s->tree) {
        next = est_tree_near(s);
        if (s->key[next] == INFINITY && !s->tree->closed) return true;
    } else {
        next = est_least_key(s);
        if (s->key[next] == INFINITY) return true;
    }
    double limit = limit_now(s, (float)D);
    if (s->key[next] < INFINITY && kin_left(s, next, (float)D) * s->share * s->kept > s->limit) {
        /* (with groups: a list of a group not opened may come before it,
         * and such a list's share is nothing: which is next has to be known) */
        if (!s->tree || !est_tree_before(s, next)) return false;
        next = est_tree_key(s);
        if (kin_left(s, next, (float)D) * s->share * s->kept > s->limit) return false;
    }
    limit /= s->kept;
    if (s->tree) est_tree_settle(s, D);
    return within(s, s->left, (float)D, limit) <= limit;
}

size_t ivf_est_rows(IvfEstQuery *s, double D) {
    if (s->tree) est_tree_settle(s, D); /* (not known: every group is opened) */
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
    for (;;) {
        double hits[IVF_TAIL] = {0}, rows[IVF_TAIL] = {0}, sum = 0, all = 0;
        const uint64_t *mask = est_blocks(s);
        const int nl = est_padded(s->nlist);
        for (int b0 = est_block_from(mask, 0, nl); b0 < nl; b0 = est_block_from(mask, b0 + LANES, nl)) {
            for (int c = b0; c < b0 + LANES && c < s->nlist; c++) {
                float z = (s->mid[c] - hi) * s->isd[c], b = (z - Z0) * Z_STEPS;
                int at = b < 0 ? 0 : b >= IVF_TAIL ? IVF_TAIL - 1 : (int)b;
                hits[at] += s->rows[c] * tail_at(s->e, s->near[c], z);
                rows[at] += s->rows[c];
                all += s->rows[c];
            }
        }
        if (mask) { /* the lists of the other blocks: beyond every table, where the lists of groups not opened stand */
            const double others = (s->tree ? s->e->grp->rows_all : s->rows_all) - all;
            hits[IVF_TAIL - 1] += others * s->e->tail[0][IVF_TAIL - 1];
            rows[IVF_TAIL - 1] += others;
            all += others;
        }
        int i = IVF_TAIL;
        while (i-- > 0) { /* the least likely lists are left out */
            sum += hits[i];
            if (sum > limit) break;
            all -= rows[i];
        }
        /* (the lists of groups not opened stand at the far end: right, unless
         * one of them may be among those not left out) */
        if (s->tree && est_tree_bins(s, hi, i)) continue;
        return (size_t)(all > 0 ? all : 0);
    }
}
