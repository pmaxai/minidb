/* The bounds of a list's rows by angles (ivf_int.h ivf_less, ivf_more,
 * ivf_least, ivf_annulus): for unit vectors q (the query), c (a centroid) and
 * x (a row of its list) they have to hold, be no worse than those of flat
 * space, and be reached where the three lie on one great circle. */
#include "../src/ivf_int.h"

#include <math.h>
#include <stdio.h>

static int failed;
#define CHECK(c) \
    do { \
        if (!(c)) printf("line %d: %s\n", __LINE__, #c), failed = 1; \
    } while (0)

static uint64_t state = 17;
static double unit(void) {
    state = state * 6364136223846793005ULL + 1442695040888963407ULL;
    return (double)(state >> 33) / 1073741824.0 - 1;
}

enum { DIMS = 8 };

/* A unit vector near `by` (NULL: anywhere). */
static void draw(double *v, const double *by, double spread, int dims) {
    double s = 0;
    for (int i = 0; i < dims; i++) v[i] = (by ? by[i] : 0) + unit() * (by ? spread : 1), s += v[i] * v[i];
    for (int i = 0; i < dims; i++) v[i] /= sqrt(s);
}

static double apart(const double *a, const double *b, int dims) {
    double s = 0;
    for (int i = 0; i < dims; i++) s += (a[i] - b[i]) * (a[i] - b[i]);
    return sqrt(s);
}

int main(void) {
    for (int round = 0; round < 200000 && !failed; round++) {
        const int dims = 2 + round % (DIMS - 1);
        double q[DIMS], c[DIMS], x[DIMS];
        draw(c, NULL, 0, dims);
        draw(x, c, 0.05 + (round % 7) * 0.3, dims);
        draw(q, round % 3 ? c : NULL, 0.2 + (round % 5) * 0.4, dims);
        const double d = apart(q, c, dims), r = apart(c, x, dims), qx = apart(q, x, dims);
        CHECK(ivf_less(d, r) <= qx + 1e-9 && ivf_less(d, r) >= d - r - 1e-12);
        CHECK(ivf_more(d, r) >= qx - 1e-9 && ivf_more(d, r) <= (d + r < 2 ? d + r : 2) + 1e-12);
        CHECK(ivf_least(false, d, r) <= qx && ivf_least(true, d, r) <= qx);
        double from, to;
        ivf_annulus(false, false, qx * qx / 2, d, d, &from, &to);
        CHECK(from <= r && r <= to);
        ivf_annulus(true, true, qx, d, d, &from, &to);
        CHECK(from <= r && r <= to);
    }
    for (double a = 0.05; a < 3; a += 0.1) { /* q, c and x at angles a and b of c on a circle */
        for (double b = 0.05; b < 3; b += 0.1) {
            const double d = 2 * sin(a / 2), r = 2 * sin(b / 2);
            CHECK(fabs(ivf_less(d, r) - (a > b ? 2 * sin((a - b) / 2) : 0)) < 1e-9);
            CHECK(fabs(ivf_more(d, r) - (a + b < 3.14159265 ? 2 * sin((a + b) / 2) : 2)) < 1e-6);
        }
    }
    const float ones[3] = {1, 1.000001f, 0.9999999f}, not[3] = {1, 0, 1};
    CHECK(!ivf_flat(false, ones, 3) && ivf_flat(true, ones, 3) && ivf_flat(false, not, 3));
    return failed;
}
