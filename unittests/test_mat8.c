/* The 8-bit products and the attention of the text models (mat8.h), for
 * every kind of kernels this processor has and for the NEON ones on a C
 * model of the intrinsics: against products in f64, and with each other
 * where they round alike. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mat8_int.h"

/* (gcc -DNEON_MODEL -Wl,--allow-multiple-definition … takes the model on ARM64, too) */
#if !defined(__aarch64__) || defined(NEON_MODEL)
#undef NEON_MODEL
#define NEON_MODEL 1
#include "../src/neon.c"
#ifdef I8MM_TOO /* test_mat8_i8mm.c: those of mat8_i8mm.c (the same names again) */
#define mat8_i8mm mat8_i8mm_model
#define neon_attention neon_attention_model
#define neon_keys neon_keys_model
#define neon_keys_room neon_keys_room_model
#include "../src/neon_attention.c"
#undef ADD
#include "../src/mat8_i8mm.c"
#else
#define mat8_neon mat8_neon_model
#include "../src/mat8_neon.c"
#endif
#undef VEC_FN
#undef ROWS
#endif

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
/* Like a normal one, some far larger. */
static float number(void) {
    float v = rnd();
    v += rnd();
    v = (v + rnd()) / 3;
    return rand() % 300 == 0 ? v * 30 : v;
}

static float *numbers(size_t n) {
    float *p = xaligned((n + 16) * sizeof(float), 0);
    for (size_t i = 0; i < n; i++) p[i] = number();
    return p;
}

/* The share of the squares of x's n numbers that y is off by. */
static double off(const float *x, const double *y, size_t n) {
    double d = 0, s = 1e-30;
    for (size_t i = 0; i < n; i++) {
        d += (x[i] - y[i]) * (x[i] - y[i]);
        s += y[i] * y[i];
    }
    return d / s;
}

static void multiply(const float *X, const float *W, const float *b, int T, int in, int out, double *Y) {
    for (int t = 0; t < T; t++) {
        for (int o = 0; o < out; o++) {
            double s = b[o];
            for (int i = 0; i < in; i++) s += (double)X[t * in + i] * W[o * in + i];
            Y[t * out + o] = s;
        }
    }
}

typedef struct Kind {
    const char *name;
    const Mat8Ops *ops;
    int alike; /* kinds with the same number give the same bits */
    bool halves; /* attention in bf16 */
} Kind;

static void products(const Kind *kinds, int nk, int T, int in, int mid, int out) {
    float *X = numbers((size_t)T * (size_t)in), *W = numbers((size_t)in * (size_t)mid), *W2 = numbers((size_t)mid * (size_t)out);
    float *b = numbers((size_t)mid), *b2 = numbers((size_t)out);
    double *Y = xmalloc(sizeof(double) * (size_t)T * (size_t)mid), *Z = xmalloc(sizeof(double) * (size_t)T * (size_t)out);
    float *G = xmalloc(sizeof(float) * (size_t)T * (size_t)mid);
    for (int t = 0; t < T; t++) X[(size_t)t * (size_t)in] *= 20; /* always the same large one */
    multiply(X, W, b, T, in, mid, Y);
    for (int i = 0; i < T * mid; i++) G[i] = (float)(Y[i] * 0.5 * erfc(-Y[i] / sqrt(2)));
    multiply(G, W2, b2, T, mid, out, Z);
    float *first[8][2] = {{NULL}};
    for (int k = 0; k < nk; k++) {
        mat8_use(kinds[k].ops);
        void *room = xaligned(mat8_room(mid, in), 1), *room2 = xaligned(mat8_room(out, mid), 1);
        Mat8 *m = mat8_pack(W, mid, in, room), *m2 = mat8_pack(W2, out, mid, room2);
        Act8 *x = act8_make(T, in, false), *g = act8_make(T, mid, true);
        float *y = xaligned(sizeof(float) * (size_t)T * (size_t)mid + 64, 1), *z = xaligned(sizeof(float) * (size_t)T * (size_t)out + 64, 1);
        act8_fill(x, X, T);
        const int half = mid / 2 / 32 * 32;
        mat8_linear(m, x, b, half, mid, y); /* in two parts */
        mat8_linear(m, x, b, 0, half, y);
        act8_begin(g, T);
        mat8_linear_gelu(m, x, b, 0, half, g);
        mat8_linear_gelu(m, x, b, half, mid, g);
        act8_end(g);
        mat8_linear(m2, g, b2, 0, out, z);
        const double ey = off(y, Y, (size_t)T * (size_t)mid), ez = off(z, Z, (size_t)T * (size_t)out);
        CHECK(ey < 2e-3, "%s %d x %d x %d: %g", kinds[k].name, T, in, mid, ey);
        const double most = T * out < 100 ? 6e-3 : 4e-3; /* (a mean over few numbers varies more) */
        CHECK(ez < most, "%s %d x %d x %d x %d: %g", kinds[k].name, T, in, mid, out, ez);
        float **same = first[kinds[k].alike];
        if (!same[0]) {
            same[0] = y;
            same[1] = z;
        } else {
            CHECK(memcmp(same[0], y, sizeof(float) * (size_t)T * (size_t)mid) == 0, "%s %d x %d x %d", kinds[k].name, T, in, mid);
            free(y);
            free(z);
        }
        act8_free(x);
        act8_free(g);
        mat8_free(m);
        mat8_free(m2);
        free(room);
        free(room2);
    }
    for (int i = 0; i < 8; i++) {
        free(first[i][0]);
        free(first[i][1]);
    }
    free(X);
    free(W);
    free(W2);
    free(b);
    free(b2);
    free(Y);
    free(Z);
    free(G);
}

static void attention(const Kind *kinds, int nk, int T, int H, int heads) {
    const size_t n = (size_t)T * (size_t)H;
    float *Q = numbers(n), *K = numbers(n), *V = numbers(n);
    double *C = calloc(n, sizeof *C);
    const int dh = H / heads;
    for (int h = 0; h < heads; h++) {
        for (int i = 0; i < T; i++) {
            double *p = xmalloc(sizeof(double) * (size_t)T), sum = 0;
            for (int j = 0; j < T; j++) {
                double s = 0;
                for (int d = h * dh; d < (h + 1) * dh; d++) s += (double)Q[i * H + d] * K[j * H + d];
                sum += p[j] = exp(s / sqrt(dh));
            }
            for (int j = 0; j < T; j++) {
                for (int d = h * dh; d < (h + 1) * dh; d++) C[i * H + d] += p[j] / sum * V[j * H + d];
            }
            free(p);
        }
    }
    for (int k = 0; k < nk; k++) {
        mat8_use(kinds[k].ops);
        const double limit = kinds[k].halves ? 1e-4 : 1e-7;
        float *c = xaligned(sizeof(float) * n, 1);
        const int some = heads / 2;
        mat8_attention(&(Attention){Q, K, V, NULL, c, T, H, heads}, some, heads, 0, T);
        mat8_attention(&(Attention){Q, K, V, NULL, c, T, H, heads}, 0, some, 0, T);
        double e = off(c, C, n);
        CHECK(e < limit, "%s attention %d x %d / %d: %g", kinds[k].name, T, H, heads, e);
        /* by rows, with keys and values from a room filled in parts */
        void *room = xaligned(mat8_keys_room(T, H, heads), 0);
        const int at = T / 2 / 16 * 16;
        const size_t skip = (size_t)at * (size_t)H;
        mat8_keys(room, K + skip, V + skip, T, H, heads, at, T);
        mat8_keys(room, K, V, T, H, heads, 0, at);
        memset(c, 0, sizeof(float) * n);
        mat8_attention(&(Attention){Q + skip, NULL, NULL, room, c + skip, T, H, heads}, 0, heads, at, T);
        mat8_attention(&(Attention){Q, NULL, NULL, room, c, T, H, heads}, 0, heads, 0, at);
        e = off(c, C, n);
        CHECK(e < limit, "%s attention by rows %d x %d / %d: %g", kinds[k].name, T, H, heads, e);
        free(room);
        free(c);
    }
    free(Q);
    free(K);
    free(V);
    free(C);
}

int main(void) {
    static const char *const all[] = {"amx tiles", "avx512 vnni", "avx vnni", "avx2", "neon", "neon i8mm", "neon i8mm bf16"};
    srand(11);
    for (int only = 0; only < 5; only++) {
        /* the reference for bits is the first of its likes (the choice
         * between AVX-VNNI and AVX2 is one for the whole program, so the
         * kinds with it are tested on their own) */
        Kind kinds[7];
        int n = 0;
        const Mat8Ops *o = mat8_tiles();
        if (o) kinds[n++] = (Kind){all[0], o, 0, true};
        o = mat8_avx512();
        if (o) kinds[n++] = (Kind){all[1], o, 0, false};
        setenv("MINIDB_INT8_ISA", only % 2 ? "avx2" : "avxvnni", 1);
        o = mat8_avx2();
        if (o) kinds[n++] = (Kind){all[only % 2 ? 3 : 2], o, only % 2 ? 1 : 2, false};
        /* (3: their sums of sizes round differently from the others': scales differ in the last bit) */
#ifndef I8MM_TOO
#ifdef NEON_MODEL
        o = mat8_neon_model();
#else
        o = mat8_neon();
#endif
        if (o) kinds[n++] = (Kind){all[4], o, 3, false};
#endif
#if defined(I8MM_TOO) || !defined(NEON_MODEL)
#ifdef NEON_MODEL
#define mat8_i8mm mat8_i8mm_model
#endif
        o = mat8_i8mm(false);
        if (o) kinds[n++] = (Kind){all[5], o, 3, false};
        const Mat8Ops *h = mat8_i8mm(true);
        if (h && h != o) kinds[n++] = (Kind){all[6], h, 3, true};
#endif
        static const int T[] = {1, 2, 5, 13, 17, 32, 33, 50};
        for (size_t i = 0; i < sizeof T / sizeof *T; i++) {
            /* (one after the other: compilers differ in the order of arguments) */
            const int out = 1 + rand() % 60, mid = 1 + rand() % 90, in = 7 + rand() % 90;
            products(kinds, n, T[i], in, mid, out);
            attention(kinds, n, T[i], 4 * (3 + rand() % 12), 4);
        }
        products(kinds, n, 40, 384, 512, 384);
        attention(kinds, n, 70, 384, 12);
    }
    if (bad) printf("%d checks failed\n", bad);
    return bad != 0;
}
