/* Method ivf_est with the index's groups of lists (ivf_groups.c): a search
 * below recall 1 without the pass over all lists' means.
 *
 * The estimate (ivf_est.c) has five numbers per list, made from the
 * query's product with the list's mean, and uses them in two ways: the
 * list with the least key is read next, and the rows expected within the
 * k-th distance D are summed over the lists not read, by z = (mid − D) ·
 * isd through the tail tables. The lists of a group share bounds for
 * both, from one product with the group's centre G:
 *   mid = |q − m|² + E ≥ (|q − G| − rho)² + E_min   (rho ≥ |m − G|),
 * less what the products in 8 bits can be off; key ≥ that − 2.5 · sv · the
 * largest sd; z ≥ (that − D) · the least isd. A group is opened (its lists
 * get their numbers: the same as the pass over all lists gives them,
 * est_numbers and ivf_bytes_dots_at) when the search cannot do without:
 * - the next list: while a group's bound of the key is not above the least
 *   key known (est_tree_key);
 * - the rows expected within D: until the groups not opened can hold
 *   next to nothing of them, by the largest tail at their bound of z (a
 *   millionth of what the target allows: est_tree_settle);
 * - the rows a search will read (ivf_est_rows): the same, and no group may
 *   reach down to the lists that count there (est_tree_bins);
 * - a row the query was made from (kin_left): the groups near enough to
 *   count there (est_tree_near).
 * Until then its lists stand in the query's arrays as lists read stand
 * there (key +∞, no rows left) and beyond every table (mid 1e30). So the
 * search reads the same lists and stops at the same place as without
 * groups; only a sum within a millionth of its limit could fall the other
 * way.
 *
 * What a query multiplies: the groups' centres, the means of the sample
 * rows' lists (the spread needs them before anything else) and of the
 * lists of the groups opened. */
#include "ivf_est.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "util.h"

/* What the groups not opened may hold of the rows a sum is compared with,
 * as a share of the least limit there is (est_tree_begin). */
#define NOTHING 1e-6

void est_groups_free(EstGroups *g) {
    if (!g) return;
    free(g->rho);
    free(g->min_e);
    free(g->min_isd);
    free(g->max_sd);
    free(g->max_nm);
    free(g->max_err);
    free(g->rows);
    free(g->slist);
    ivf_bytes_free(g->smean8);
    free(g->spos);
    free(g);
}

static float up(double x) {
    float f = (float)x;
    return (double)f < x ? nextafterf(f, INFINITY) : f;
}

static float down(double x) {
    float f = (float)x;
    return (double)f > x ? nextafterf(f, -INFINITY) : f;
}

void est_groups_moved(Ivf *ix, int c) {
    IvfEst *e = ix->est;
    EstGroups *g = e ? e->grp : NULL;
    if (!g) return;
    const uint32_t dims = ix->dims;
    const int k = ivf_groups_of(ix->groups, (uint32_t)c);
    const float *m = e->mean + (size_t)c * dims, *centre = ivf_groups_centre(ix->groups, k);
    double d2 = 0, mm = 0;
    for (uint32_t i = 0; i < dims; i++) {
        const double x = (double)m[i] + ix->from[i] - centre[i];
        d2 += x * x, mm += (double)m[i] * m[i];
    }
    const float rho = up(sqrt(d2) * (1 + 1e-6) + 1e-7), nm = up(sqrt(mm) * (1 + 1e-6));
    if (rho > g->rho[k]) g->rho[k] = rho;
    if (nm > g->max_nm[k]) g->max_nm[k] = nm;
    if (e->mean8) {
        const float err = up(ivf_bytes_err(e->mean8, c, m));
        if (err > g->max_err[k]) g->max_err[k] = err;
        if (g->smean8 && g->spos[c] >= 0) ivf_bytes_copy(g->smean8, g->spos[c], e->mean8, c);
    }
}

void est_groups_stats(Ivf *ix) {
    IvfEst *e = ix->est;
    EstGroups *g = e ? e->grp : NULL;
    if (!g) return;
    const size_t w = (size_t)est_padded(e->nlist);
    const float *s = e->stat;
    for (int k = 0; k < g->n; k++) g->min_e[k] = g->min_isd[k] = INFINITY, g->max_sd[k] = g->rows[k] = 0;
    g->rows_max = 0, g->rows_all = 0;
    for (int c = 0; c < e->nlist; c++) {
        const int k = ivf_groups_of(ix->groups, (uint32_t)c);
        /* (E as the query's mid has it: S_OFF − |mean|², both floats) */
        const float E = down(((double)s[S_OFF * w + c] - (double)e->mm[c]) * (1 - 1e-6) - 1e-7);
        if (E < g->min_e[k]) g->min_e[k] = E;
        if (s[S_ISD * w + c] < g->min_isd[k]) g->min_isd[k] = s[S_ISD * w + c];
        if (s[S_SD * w + c] > g->max_sd[k]) g->max_sd[k] = s[S_SD * w + c];
        g->rows[k] += s[S_ROWS * w + c];
        g->rows_all += s[S_ROWS * w + c];
    }
    for (int k = 0; k < g->n; k++) g->rows_max = g->rows[k] > g->rows_max ? g->rows[k] : g->rows_max;
}

void ivf_est_groups(Ivf *ix) {
    IvfEst *e = ix->est;
    if (!e) return;
    est_groups_free(e->grp);
    e->grp = NULL;
    if (!ix->groups || !e->mean) return;
    const int n = ivf_groups_count(ix->groups);
    EstGroups *g = xcalloc(1, sizeof *g);
    g->of = ix->groups;
    g->n = n;
    g->rho = xcalloc((size_t)est_padded(n) + 1, sizeof(float));
    g->min_e = xcalloc((size_t)est_padded(n) + 1, sizeof(float));
    g->min_isd = xcalloc((size_t)est_padded(n) + 1, sizeof(float));
    g->max_sd = xcalloc((size_t)est_padded(n) + 1, sizeof(float));
    g->max_nm = xcalloc((size_t)est_padded(n) + 1, sizeof(float));
    g->max_err = xcalloc((size_t)est_padded(n) + 1, sizeof(float));
    g->rows = xcalloc((size_t)est_padded(n) + 1, sizeof(float));
    /* What a query multiplies with: the groups' centres and the lists of a
     * few groups, against all lists. Under half of them, or the estimate
     * goes without groups. */
    const bool rel = e->rel != NULL;
    bool pays = ivf_groups_any_size() || (n + 64) * 2 <= e->nlist;
    if (!rel || ivf_sample_mode() == 2) {
        /* without the sample relative to its lists' means (MINIDB_IVF_SAMPLE):
         * the sample's lists, each once, in the order of the sample; they are
         * multiplied with, too (200,000 bench rows: 894 lists in 300
         * groups, 250 lists in the sample: no gain) */
        g->slist = xmalloc(sizeof(uint32_t) * (SPREAD_ROWS + 1));
        g->spos = xmalloc(sizeof(int) * (size_t)(e->nlist + 1));
        for (int c = 0; c < e->nlist; c++) g->spos[c] = -1;
        for (int i = 0; i < e->ns; i++) {
            if (g->spos[e->list[i]] >= 0) continue;
            g->spos[e->list[i]] = g->nslist;
            g->slist[g->nslist++] = e->list[i];
        }
        g->lists_too = ivf_groups_any_size() || (n + g->nslist + 64) * 2 <= e->nlist;
        if (!rel) pays = g->lists_too;
        if (e->mean8 && g->lists_too) g->smean8 = ivf_bytes_make(e->mean, g->nslist, e->dims, true); /* (rows set below: est_groups_moved) */
    }
    if (!pays) {
        est_groups_free(g);
        return;
    }
    for (int i = 0; i < IVF_TAIL; i++) {
        for (int near = 0; near < NEARS; near++) g->tmax[i] = e->tail[near][i] > g->tmax[i] ? e->tail[near][i] : g->tmax[i];
    }
    e->grp = g;
    for (int c = 0; c < e->nlist; c++) est_groups_moved(ix, c);
    est_groups_stats(ix);
}

/* ---- a query ---- */

/* The query's products with the means of n lists into t->qc: the numbers
 * the pass over all lists gives (ivf_est_begin). */
static void products(const IvfEst *e, const float *q, const uint8_t *q8, float step, const uint32_t *lists, int n, float *qc) {
    enum { PART = 64 };
    float out[PART];
    if (q8) {
        for (int at = 0; at < n; at += PART) {
            const int m = n - at < PART ? n - at : PART;
            ivf_bytes_dots_at(e->mean8, q8, step, lists + at, m, out);
            for (int i = 0; i < m; i++) qc[lists[at + i]] = out[i];
        }
        return;
    }
    /* floats: ivf_dots multiplies rows four at a time from the first, and
     * the last few one by one: the same kernel for each row here */
    const uint32_t dims = e->dims, four = (uint32_t)e->nlist / 4 * 4;
    for (int at = 0; at < n; at += 4) {
        const float *c[4];
        uint32_t l[4];
        for (int j = 0; j < 4; j++) {
            l[j] = lists[at + j < n ? at + j : n - 1];
            c[j] = e->mean + (size_t)(l[j] < four ? l[j] : 0) * dims;
        }
        ivf_dot4(q, c, dims, out);
        for (int j = 0; j < 4 && at + j < n; j++) qc[l[j]] = l[j] < four ? out[j] : ivf_dotf(q, e->mean + (size_t)l[j] * dims, dims);
    }
}

void est_tree_sample(const IvfEst *e, const float *q, const uint8_t *q8, float step, float *qc, Arena *a) {
    const EstGroups *g = e->grp;
    if (q8 && g->smean8) { /* (one after the other in memory: the same codes, the same numbers) */
        float *out = arena_alloc_raw(a, sizeof(float) * (size_t)(g->nslist + 4));
        ivf_bytes_dots(g->smean8, q8, step, a, out);
        for (int i = 0; i < g->nslist; i++) qc[g->slist[i]] = out[i];
    } else {
        products(e, q, q8, step, g->slist, g->nslist, qc);
    }
    ivf_tree_lists += g->nslist;
}

/* List c's block joins those the query's loops go over: its other lists
 * stand there as lists read do, and beyond every table. */
static inline void block_in(IvfEstQuery *s, uint32_t c) {
    EstTree *t = s->tree;
    const uint32_t b = c / LANES;
    if (t->mask[b / 64] >> (b % 64) & 1) return;
    t->mask[b / 64] |= (uint64_t)1 << (b % 64);
    for (uint32_t i = b * LANES; i < (b + 1) * LANES; i++) s->mid[i] = 1e30f, s->isd[i] = 1, s->key[i] = INFINITY, s->left[i] = 0, s->near[i] = 0;
}

/* The numbers of n lists whose products are in t->qc. */
static void fill(IvfEstQuery *s, const uint32_t *lists, int n) {
    const EstTree *t = s->tree;
    const IvfEst *e = s->e;
    const size_t w = (size_t)est_padded(e->nlist);
    const float *stat = e->stat;
    float p[LANES], off[LANES], sd[LANES], isd[LANES], ie[LANES], rows[LANES], mm[LANES];
    float mid[LANES], oisd[LANES], key[LANES], left[LANES];
    int near[LANES];
    for (int at = 0; at < n; at += LANES) {
        const int m = n - at < LANES ? n - at : LANES;
        for (int i = 0; i < LANES; i++) {
            const uint32_t c = lists[at + (i < m ? i : 0)];
            p[i] = t->qc[c], off[i] = stat[S_OFF * w + c], sd[i] = stat[S_SD * w + c], isd[i] = stat[S_ISD * w + c];
            ie[i] = stat[S_IE * w + c], rows[i] = stat[S_ROWS * w + c], mm[i] = e->mm[c];
        }
        est_numbers(p, off, sd, isd, ie, rows, mm, t->qq, t->sv, t->share, mid, oisd, key, left, near);
        for (int i = 0; i < m; i++) {
            const uint32_t c = lists[at + i];
            block_in(s, c);
            s->mid[c] = mid[i], s->isd[c] = oisd[i], s->left[c] = left[i], s->near[c] = near[i];
            s->key[c] = rows[i] <= 0 ? INFINITY : key[i];
        }
    }
}

static void least_key(EstTree *t) { t->gmin = t->closed ? t->gkey[ivf_argmin(t->gkey, t->ng)] : INFINITY; }

static void open_group(IvfEstQuery *s, int g) {
    EstTree *t = s->tree;
    uint32_t n;
    const uint32_t *lists = ivf_groups_lists(t->ix->groups, g, &n);
    products(t->e, t->q, t->q8, t->step, lists, (int)n, t->qc);
    fill(s, lists, (int)n);
    ivf_tree_lists += n;
    if (t->nkin > 0 && t->gkk[g] < s->best) t->nkin--;
    t->gkey[g] = INFINITY;
    t->closed--;
}

/* Every group at once: the pass over all lists after all (a query that
 * most groups may matter to: opening them one by one would cost more). */
static void open_all(IvfEstQuery *s) {
    EstTree *t = s->tree;
    const IvfEst *e = t->e;
    if (t->q8) ivf_bytes_dots(e->mean8, t->q8, t->step, t->a, t->qc);
    else ivf_dots(t->q, e->mean, e->dims, e->nlist, t->qc);
    /* (the last block's lanes past the lists: est_fill_all reads them; they
     * have no rows, so any number gives the same sums, but not one never written) */
    for (int c = e->nlist; c < est_padded(e->nlist); c++) t->qc[c] = 0;
    est_fill_all(s, t->qc, t->qq, t->sv, t->share);
    for (int i = 0; i < s->nread; i++) s->key[s->read[i]] = INFINITY, s->left[s->read[i]] = 0;
    ivf_tree_lists += e->nlist;
    for (int g = 0; g < t->ng; g++) t->gkey[g] = INFINITY;
    t->closed = t->nkin = 0;
    t->gmin = INFINITY;
    t->all = true;
}

void est_tree_begin(IvfEstQuery *s, const Ivf *ix, const float *qn, double nn, const float *q, const uint8_t *q8,
                    float step, float qq, float sv, float *qc, Arena *a) {
    const IvfEst *e = s->e;
    const EstGroups *g = e->grp;
    const int ng = g->n, pad = est_padded(ng), nl = e->nlist;
    EstTree *t = arena_alloc(a, sizeof *t);
    *t = (EstTree){.ix = ix, .e = e, .a = a, .q = q, .q8 = q8, .step = step, .qq = qq, .sv = sv, .share = (float)s->share,
                   .qc = qc, .dseen = -INFINITY, .ng = ng, .closed = ng, .nkin = -1};
    t->gkey = arena_alloc_raw(a, sizeof(float) * 5 * (size_t)pad);
    t->gmid = t->gkey + pad, t->gisd = t->gmid + pad, t->gkk = t->gisd + pad, t->gdk = t->gkk + pad;
    t->mask = arena_alloc(a, sizeof(uint64_t) * (size_t)(est_padded(nl) / LANES / 64 + 1));
    s->tree = t;
    block_in(s, 0); /* (the first block always: list 0 is the answer when no list has a key) */
    /* "next to nothing": what the groups not opened may hold at most of the
     * rows a sum is compared with, NOTHING of the least such limit (ivf_est.c
     * limit_now, ivf_est_rows), each group its share: with as many rows as
     * the largest group has, a group holds no more from the z on at which
     * the largest tail is that small (zs; none: +∞, every group is opened) */
    const double each = NOTHING * s->limit / s->share * 5 / (s->k + 5) / (2.0 * ng);
    int lo_bin = 0, hi_bin = IVF_TAIL;
    while (lo_bin < hi_bin) { /* (the tails fall with z) */
        const int m = (lo_bin + hi_bin) / 2;
        if ((double)g->rows_max * (double)g->tmax[m] <= each) hi_bin = m;
        else lo_bin = m + 1;
    }
    const float zs = lo_bin < IVF_TAIL ? (Z0 + (float)(lo_bin + 1) / Z_STEPS) * (lo_bin + 1 > -Z0 * Z_STEPS ? 1 + 1e-5f : 1 - 1e-5f) : INFINITY;
    /* the groups' bounds: |qn − G|² in [lo, hi] (ivf_groups_d2), what the
     * products with the means may be off (as ivf_search.c center_d2 reckons
     * for the centroids), and the floats' own rounding */
    double *lo = arena_alloc_raw(a, sizeof(double) * 2 * (size_t)(ng + 1)), *hi = lo + ng + 1;
    ivf_groups_d2(ix, qn, nn, a, lo, hi);
    ivf_tree_groups += ng;
    double eq = 0, nqb = sqrt((double)qq) * (1 + 1e-6);
    if (q8) ivf_bytes_query_err(q, e->dims, q8, step, &eq, &nqb);
    /* (floats, 16 groups at a time: every step leaves a part in 100,000 of
     * room, a thousand times what a float rounds by) */
    const float round = 1e-5f * (1 + qq), feq = q8 ? (float)(eq * (1 + 1e-5)) : 0;
    const float fnq = (float)((q8 ? nqb : 4e-6 * nqb) * (1 + 1e-5)), tiny = q8 ? (float)(4e-6 * nqb * (1 + 1e-5)) : 0;
    const float kin = KIN_U / KIN_STEPS * (1 + 1e-5f), less = 1 - 1e-5f, more = 1 + 1e-5f;
    float *flo = arena_alloc_raw(a, sizeof(float) * (size_t)pad);
    for (int k = 0; k < ng; k++) flo[k] = lo[k] > 0 ? (float)lo[k] * less : 0;
    for (int k = ng; k < pad; k++) flo[k] = 0;
    const vf zero = {0};
    for (int k = 0; k < pad; k += LANES) { /* (the group arrays of e->grp are padded) */
        vf far;
        for (int i = 0; i < LANES; i++) far[i] = sqrtf(flo[k + i]);
        far = far * less - load(g->rho + k);
        far = (vf)((vi)far & (far > zero));
        vf nm = load(g->max_nm + k), err = load(g->max_err + k);
        /* 8 bits: |q − q̃||m| + |q̃||m − m̃| and the scaling's rounding; floats: their rounding */
        vf off = q8 ? feq * nm + fnq * err + tiny * (nm + err) : fnq * nm;
        vf mid = far * far * less + load(g->min_e + k) - 2 * off - round;
        vf isd = load(g->min_isd + k) / sv * less;
        vf key = mid - 2.5f * sv * load(g->max_sd + k) * more - round;
        *(vf *)(void *)(t->gmid + k) = mid;
        *(vf *)(void *)(t->gisd + k) = isd;
        *(vf *)(void *)(t->gkey + k) = key;
        /* kin_left is nothing from u = (key − best) · isd · KIN_STEPS ≥ KIN_U on */
        *(vf *)(void *)(t->gkk + k) = key - kin / isd - round;
        /* z = (mid − D) · isd ≥ zs while D ≤ mid − zs / isd */
        *(vf *)(void *)(t->gdk + k) = mid - zs / isd - round;
    }
    for (int k = ng; k < pad; k++) t->gkey[k] = INFINITY;
    least_key(t);
}

int est_tree_key(IvfEstQuery *s) {
    enum { FEW = 4 };
    EstTree *t = s->tree;
    for (;;) {
        const int c = est_least_key(s);
        if (!t->closed || !(t->gmin <= s->key[c])) return c;
        /* the groups that may hold a lesser key: a few are opened; when the
         * lists near the query are read and the next is one of all the far
         * ones (bounds of 0.6-0.9 for keys of 1.6 at 1M bench rows: every
         * group would be opened in turn), the pass over all lists it is */
        int open[FEW], n = 0;
        const float least = s->key[c];
        if (least == INFINITY) { /* (no list to compare with: the nearest group first) */
            const int g = ivf_argmin(t->gkey, t->ng);
            if (t->gkey[g] == INFINITY) return c; /* (no bound left to go by) */
            open_group(s, g);
            least_key(t);
            continue;
        }
        for (int g = 0; g < t->ng && n <= FEW; g++) {
            if (t->gkey[g] <= least && t->gkey[g] != INFINITY) {
                if (n < FEW) open[n] = g;
                n++;
            }
        }
        if (!n) return c; /* (no bound left to go by) */
        if (n > FEW) {
            open_all(s);
            return ivf_argmin(s->key, s->nlist);
        }
        for (int i = 0; i < n; i++) open_group(s, open[i]);
        least_key(t);
    }
}

bool est_tree_before(const IvfEstQuery *s, int c) { return s->tree->closed && s->tree->gmin <= s->key[c]; }

int est_tree_near(IvfEstQuery *s) {
    EstTree *t = s->tree;
    if (t->nkin < 0) { /* (the first key is known now) */
        t->nkin = 0;
        for (int g = 0; g < t->ng; g++) t->nkin += t->gkey[g] != INFINITY && t->gkk[g] < s->best;
    }
    for (;;) {
        const int c = est_least_key(s);
        if (!t->nkin || !(t->gmin <= s->key[c])) return c;
        bool any = false;
        for (int g = 0; g < t->ng; g++) {
            if (t->gkey[g] != INFINITY && t->gkey[g] <= s->key[c] && t->gkk[g] < s->best) open_group(s, g), any = true;
        }
        if (!any) return c;
        least_key(t);
    }
}

/* The z-bin that no list of group g is below at the squared distance D
 * (-1: below the tables, where every row counts). */
static inline int bin_of(const EstTree *t, int g, float D) {
    const float x = ((t->gmid[g] - D) * t->gisd[g] - Z0) * Z_STEPS;
    return !(x > 0) ? -1 : x < IVF_TAIL - 1 ? (int)x : IVF_TAIL - 1;
}

void est_tree_settle(IvfEstQuery *s, double D) {
    EstTree *t = s->tree;
    const float d = D < 3e38 ? up(D) : INFINITY;
    if (!t->closed || d <= t->dseen) return;
    t->dseen = d;
    int n = 0;
    for (int k = 0; k < t->ng; k++) n += t->gkey[k] != INFINITY && !(t->gdk[k] >= d);
    if (!n) return;
    if (n * 4 > t->ng) {
        open_all(s);
        return;
    }
    for (int k = 0; k < t->ng; k++) {
        if (t->gkey[k] != INFINITY && !(t->gdk[k] >= d)) open_group(s, k);
    }
    least_key(t);
}

bool est_tree_bins(IvfEstQuery *s, double D, int bin) {
    EstTree *t = s->tree;
    if (!t->closed || bin < 0) return false;
    bool any = false;
    for (int k = 0; k < t->ng; k++) {
        if (t->gkey[k] != INFINITY && bin_of(t, k, (float)D) <= bin) open_group(s, k), any = true;
    }
    if (any) least_key(t);
    return any;
}
