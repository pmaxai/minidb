/* The NEON kernels against plain loops: on ARM64 the real ones, elsewhere
 * neon.c on a C model of the intrinsics. */
#include <stdio.h>
#include <stdlib.h>

#ifdef __aarch64__
#include "neon.h"
#else
#define NEON_MODEL 1
#include "../src/neon.c"
#endif

#include "bert_ops.h"
#include "vcache_kern.h"

#include <math.h>
#include <string.h>

static int bad;
#define CHECK(c, ...) \
    do { \
        if (!(c)) { \
            bad++; \
            printf("%s:%d: %s: ", __FILE__, __LINE__, #c); \
            printf(__VA_ARGS__); \
            printf("\n"); \
        } \
    } while (0)

static float rnd(void) { return (float)rand() / (float)RAND_MAX * 2 - 1; }
static bool near(double a, double b, double rel) { return fabs(a - b) <= rel * (1 + fabs(b)); }

int main(void) {
    enum { N = 1100 };
    static float a[4][N], b[N], x[N], y[N], w[N], y2[N];
    static double acc[N], acc2[N];
    static int16_t q[N];
    static int8_t c[N], h[N], l[N], c2[N];
    srand(7);
    for (int round = 0; round < 300; round++) {
        uint32_t n = round < 80 ? (uint32_t)round : (uint32_t)(rand() % N);
        for (uint32_t i = 0; i < n; i++) {
            for (int j = 0; j < 4; j++) a[j][i] = rnd();
            b[i] = rnd(), x[i] = rnd() * 3, w[i] = rnd(), acc[i] = acc2[i] = rnd();
            q[i] = (int16_t)(rand() % 65279 - 32639), c[i] = (int8_t)(rand() % 255 - 127);
            if (rand() % 20 == 0) q[i] = rand() % 2 ? 32639 : -32639, c[i] = 127;
            int lo = (int8_t)(q[i] & 0xFF);
            l[i] = (int8_t)lo, h[i] = (int8_t)((q[i] - lo) / 256);
        }
        double s = 0, na = 0, nb = 0, d2 = 0;
        int64_t qc = 0;
        for (uint32_t i = 0; i < n; i++) {
            s += (double)a[0][i] * b[i], na += (double)a[0][i] * a[0][i], nb += (double)b[i] * b[i];
            d2 += ((double)a[0][i] - b[i]) * ((double)a[0][i] - b[i]);
            qc += (int32_t)q[i] * c[i];
        }
        double r[3];
        neon_cos3(a[0], b, n, r);
        CHECK(near(r[0], s, 1e-6) && near(r[1], na, 1e-6) && near(r[2], nb, 1e-6), "n %u: %g %g", n, r[0], s);
        CHECK(near(neon_l2sq(a[0], b, n), d2, 1e-6), "n %u", n);
        CHECK(near(neon_dot(a[0], b, n), s, 1e-4), "n %u", n);
        const float *c4[4] = {a[0], a[1], a[2], a[3]};
        float o4[4];
        neon_dot4(b, c4, n, o4);
        for (int j = 0; j < 4; j++) {
            double t = 0;
            for (uint32_t i = 0; i < n; i++) t += (double)a[j][i] * b[i];
            CHECK(near(o4[j], t, 1e-4), "n %u output %d", n, j);
        }
        CHECK(neon_dot_i16_i8(q, c, n) == qc, "n %u", n);
        if (neon_has_sdot()) CHECK(neon_dot_split(h, l, c, n) == qc, "n %u", n);
        neon_add_f64(acc, b, n);
        memcpy(y, x, sizeof y);
        neon_add_f32(y, b, n);
        for (uint32_t i = 0; i < n; i++) CHECK(acc[i] == acc2[i] + b[i] && y[i] == x[i] + b[i], "n %u", n);
        /* coding */
        double ss, ss2;
        float mx, mx2;
        neon_stat(x, n, &ss, &mx);
        vc_stat_scalar(x, n, &ss2, &mx2);
        CHECK(near(ss, ss2, 1e-12) && mx == mx2, "n %u", n);
        if (n && mx > 0) {
            double rn = 1 / sqrt(ss), mxn = mx * rn;
            int lim = round % 3 ? 127 : 7;
            float f = (float)(lim / mxn * rn);
            double inv = mxn / lim, e = neon_code(x, n, f, rn, inv, c, lim), e2 = vc_code_scalar(x, n, f, rn, inv, c2, lim), t = 0;
            for (uint32_t i = 0; i < n; i++) {
                CHECK(abs(c[i] - c2[i]) <= 1 && abs(c[i]) <= lim, "n %u: code %d %d", n, c[i], c2[i]);
                double d = (double)x[i] * rn - c[i] * inv;
                t += d * d;
            }
            CHECK(near(e, t, 1e-12) && near(e, e2, 1e-6), "n %u: error %g %g %g", n, e, t, e2);
        }
        /* text models */
        memcpy(y, x, sizeof y);
        memcpy(y2, x, sizeof y2);
        neon_gelu(y, n);
        for (uint32_t i = 0; i < n; i++) y2[i] = 0.5f * y2[i] * (1 + erff(y2[i] * 0.70710678118654752f));
        for (uint32_t i = 0; i < n; i++) CHECK(near(y[i], y2[i], 1e-6), "gelu(%g) = %g, not %g", x[i], y[i], y2[i]);
        memcpy(y, x, sizeof y);
        neon_axpy(y, b, 0.37f, (int)n);
        for (uint32_t i = 0; i < n; i++) CHECK(near(y[i], x[i] + 0.37f * b[i], 1e-6), "n %u", n);
        if (n) {
            memcpy(y, x, sizeof y);
            memcpy(y2, x, sizeof y2);
            neon_layernorm(y, (int)n, w, b, 1e-12f);
            bert_ops_init();
            bert_layernorm(y2, (int)n, w, b, 1e-12f);
            for (uint32_t i = 0; i < n; i++) CHECK(near(y[i], y2[i], 1e-5), "n %u: %g %g", n, y[i], y2[i]);
        }
        /* text */
        char text[64];
        size_t len = (size_t)(rand() % 64), from = len ? (size_t)rand() % len : 0;
        for (size_t i = 0; i < len; i++) text[i] = rand() % 30 ? (char)(rand() % 26 + 'a') : ";'\"`[-/"[rand() % 7];
        size_t want = from;
        while (want < len && !strchr(";'\"`[-/", text[want])) want++;
        size_t got = neon_next_special(text, from, len);
        CHECK(got == want || (got < want && len - got < 16), "%.*s from %zu: %zu, not %zu", (int)len, text, from, got, want);
        uint8_t count[16], lo[16], hi[16];
        uint16_t rows[16];
        uint32_t bits = 0;
        for (int i = 0; i < 16; i++) lo[i] = (uint8_t)rand(), hi[i] = (uint8_t)(rand() % 3 ? rand() % 2 : rand());
        for (int i = 0; i < 16; i++) {
            count[i] = (uint8_t)(rand() % 4 ? rand() % 5 : rand());
            const int at = count[i] < 15 ? count[i] : 15, most = lo[at] | hi[at] << 8;
            rows[i] = (uint16_t)(rand() % 3 ? most + rand() % 3 - 1 : rand());
            if (count[i] && rows[i] <= most) bits |= 1u << i;
        }
        CHECK(neon_short_rows(count, rows, lo, hi) == bits, "%x, not %x", neon_short_rows(count, rows, lo, hi), bits);
    }
    /* matrix product: every shape of the blocks' edges */
    for (int round = 0; round < 200; round++) {
        int T = rand() % 10, in = 4 * (1 + rand() % 12) + (round % 5 == 0), out = 1 + rand() % 13;
        int o0 = rand() % out, o1 = o0 + rand() % (out - o0 + 1);
        float *X = malloc(sizeof(float) * (size_t)(T * in + 1)), *W = malloc(sizeof(float) * (size_t)(out * in));
        float *Y = calloc((size_t)(T * out + 1), sizeof(float));
        for (int i = 0; i < T * in; i++) X[i] = rnd();
        for (int i = 0; i < out * in; i++) W[i] = rnd();
        for (int i = 0; i < out; i++) b[i] = rnd();
        neon_linear(X, T, in, W, b, out, o0, o1, Y);
        for (int t = 0; t < T; t++) {
            for (int o = 0; o < out; o++) {
                double v = o >= o0 && o < o1 ? b[o] : 0;
                for (int k = 0; k < in && o >= o0 && o < o1; k++) v += (double)X[t * in + k] * W[o * in + k];
                CHECK(near(Y[t * out + o], v, 1e-5), "%d x %d x %d [%d, %d): %g, not %g", T, in, out, o0, o1, Y[t * out + o], v);
            }
        }
        free(X), free(W), free(Y);
    }
    return bad != 0;
}
