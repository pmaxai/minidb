/* Method centred of area list_codes (src/ivf_lists.c): what a row's int8 codes
 * miss, e, is split along its list's centroid and across it, and a query's
 * product with e is bound by
 *     |q·e − along·t| ≤ across·err' + slack
 * with t and err' from ivf_centre_row (which knows the row only by its
 * distance to the centroid, as floats have it) and along, across, slack from
 * ivf_centre_query. Checked against the products in doubles for rows near
 * and far from centroids of several lengths, and for queries anywhere:
 * near the centroid, along it, along e itself (the worst case of the bound
 * without the split), random. */
#include "../src/ivf_int.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failed;
#define CHECK(c) \
    do { \
        if (!(c)) printf("line %d: %s\n", __LINE__, #c), failed = 1; \
    } while (0)

static uint64_t state = 7;
static uint64_t next(void) {
    state = state * 6364136223846793005ULL + 1442695040888963407ULL;
    return state >> 33;
}
static double unit(void) { return (double)next() / 2147483648.0 - 0.5; }
/* (about normal, of variance 1: a sum of four) */
static double bell(void) { return (unit() + unit() + unit() + unit()) * 1.7320508075688772; }

enum { MOST = 400 };

/* x, as the index sees a row of a cosine index (ivf_row_vec): times the
 * float of 1 / its length, whose square is a sum of floats. */
static void as_index(const float *v, uint32_t d, float *x) {
    float ss = 0;
    for (uint32_t i = 0; i < d; i++) ss += v[i] * v[i];
    const float inv = (float)(1.0 / sqrt((double)ss));
    for (uint32_t i = 0; i < d; i++) x[i] = v[i] * inv;
}

static double worst_share; /* of the bound that a product used, at most */
static double narrower;    /* the bound's width over that without the split, summed */
static long cases;

static void one(uint32_t d, double clen, double spread, int kind) {
    float c[MOST], v[MOST], x[MOST], q[MOST], qn[MOST];
    double xt[MOST], e[MOST], qt[MOST];
    int8_t codes[MOST];
    /* a centroid of length clen, a row around its direction */
    double cn = 0;
    for (uint32_t i = 0; i < d; i++) c[i] = (float)bell(), cn += (double)c[i] * c[i];
    for (uint32_t i = 0; i < d; i++) c[i] = (float)(c[i] / sqrt(cn) * clen);
    const double scale = 0.01 + 100 * fabs(unit());
    for (uint32_t i = 0; i < d; i++) v[i] = (float)((c[i] / clen + spread * bell() / sqrt((double)d)) * scale);
    as_index(v, d, x);
    double ss = 0, mx = 0;
    for (uint32_t i = 0; i < d; i++) ss += (double)v[i] * v[i];
    for (uint32_t i = 0; i < d; i++) {
        xt[i] = v[i] / sqrt(ss); /* the vector of unit length */
        if (fabs(xt[i]) > mx) mx = fabs(xt[i]);
    }
    /* its codes and what they miss, as the column's copy has them (vcache.c code_row) */
    const float s = (float)(127.0 / mx), inv = 1.0f / s;
    double e2 = 0;
    for (uint32_t i = 0; i < d; i++) {
        long k = lrint(xt[i] * (double)s);
        if (k > 127) k = 127;
        if (k < -127) k = -127;
        codes[i] = (int8_t)k;
        e[i] = xt[i] - (double)k * (double)inv;
        e2 += e[i] * e[i];
    }
    const float err = (float)(sqrt(e2) * (1 + 1e-5) + 1e-6);
    /* its distance to the centroid, of floats */
    float rr = 0;
    for (uint32_t i = 0; i < d; i++) rr += (x[i] - c[i]) * (x[i] - c[i]);
    const float r = sqrtf(rr);
    const double len = ivf_centre_len(c, d);
    CHECK(fabs(len - clen) < 1e-5 * clen);
    float t, across_e;
    ivf_centre_row(r, codes, inv, err, c, len, d, &t, &across_e);
    CHECK(isfinite(t) && across_e >= 0 && (double)across_e <= (double)err * (1 + 2e-6));
    /* t is e's part along the centroid, within the slack */
    double te = 0;
    for (uint32_t i = 0; i < d; i++) te += e[i] * (double)c[i];
    te /= len;
    CHECK(fabs(te - (double)t) <= ivf_centre_slack(r, len));
    CHECK((double)across_e * (double)across_e + 1e-12 >= e2 - te * te);
    /* queries */
    for (int n = 0; n < 6; n++) {
        const int way = kind >= 0 ? kind : n;
        for (uint32_t i = 0; i < d; i++) {
            const double noise = bell() / sqrt((double)d);
            q[i] = (float)(way == 0   ? c[i] / clen + 0.45 * noise          /* near the centroid */
                           : way == 1 ? c[i] * 3                            /* along it */
                           : way == 2 ? e[i] / sqrt(e2 + 1e-300)            /* along what the codes miss */
                           : way == 3 ? -c[i] + 0.2 * noise                 /* away from it */
                           : way == 4 ? e[i] / sqrt(e2 + 1e-300) + c[i]     /* between the two */
                                      : noise);                             /* anywhere */
        }
        double qs = 0;
        for (uint32_t i = 0; i < d; i++) qs += (double)q[i] * q[i];
        if (!(qs > 1e-20)) continue;
        for (uint32_t i = 0; i < d; i++) qt[i] = q[i] / sqrt(qs);
        as_index(q, d, qn);
        double qe = 0;
        float qq = 0;
        for (uint32_t i = 0; i < d; i++) qe += qt[i] * e[i], qq += qn[i] * qn[i];
        for (int wide = 0; wide < 2; wide++) { /* (the list's radius: this row's distance, or more) */
            double along, across, slack;
            ivf_centre_query(c, len, wide ? r * 2.0 + 0.1 : r, qn, qq, d, &along, &across, &slack);
            const double width = across * (double)across_e + slack + 4e-6 * fabs((double)t);
            const double off = fabs(qe - along * (double)t);
            CHECK(off <= width);
            if (off > width) printf("  dims %u, centroid %.2f long, spread %.2f, query %d: off %.3g, width %.3g\n", d, clen, spread, way, off, width);
            if (width > 0 && off / width > worst_share) worst_share = off / width;
            if (!wide) narrower += width / ((double)err + 1e-300), cases++;
        }
    }
    /* a centroid without a direction: everything across, whatever t says */
    double along, across, slack;
    ivf_centre_query(c, 0, r, x, 1.0, d, &along, &across, &slack);
    CHECK(along == 0 && across >= 1 && slack == 0);
}

int main(void) {
    ivf_pick();
    static const uint32_t dims[] = {8, 33, 100, 384, 400};
    static const double lens[] = {1.0, 0.999999, 0.7, 1.3, 0.05};
    static const double spreads[] = {0.0, 0.05, 0.45, 1.2, 6.0};
    for (size_t a = 0; a < sizeof dims / sizeof *dims; a++) {
        for (size_t b = 0; b < sizeof lens / sizeof *lens; b++) {
            for (size_t s = 0; s < sizeof spreads / sizeof *spreads; s++) {
                for (int rep = 0; rep < 8; rep++) one(dims[a], lens[b], spreads[s], -1);
            }
        }
    }
    /* many rows as the bench has them: 384 dimensions, 0.45 around a centroid of unit length */
    narrower = 0, cases = 0;
    for (int rep = 0; rep < 2000; rep++) one(384, 1.0, 0.45, 0);
    CHECK(worst_share <= 1.0);
    CHECK(narrower / (double)cases < 0.75); /* (the split pays there) */
    if (failed) return 1;
    printf("centred: the bound held in every case (at most %.2f of its width used); near a centroid %.2f of the width without the split\n",
           worst_share, narrower / (double)cases);
    return 0;
}
