/* Simulation: rigorous bounds for the exact search on the bench's 1M data.
 * Usage: gcc -O3 -march=native -ffast-math -o /tmp/sim_list_codes tools/sim_list_codes.c -lm &&
 *   /tmp/sim_list_codes BASE.f32 QUERIES.f32 [ROWS [QUERIES]]   (the files of tests/bench.py, in its data folder)
 * Lists: k-means(300) then each cluster split into ~7 lists (as the engine's
 * ~2000 lists split the data clusters). For every query: the rows of its
 * cluster's lists; how many need an exact distance under each coding. */
#define _GNU_SOURCE
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <fcntl.h>
#include <unistd.h>
#include <time.h>

enum { D = 384 };
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec * 1e-9; }
static float dot(const float *a, const float *b) {
    float s = 0;
    for (int j = 0; j < D; j++) s += a[j] * b[j];
    return s;
}
static uint64_t st = 88172645463325252ULL;
static uint64_t rnd(void) { st ^= st << 13; st ^= st >> 7; st ^= st << 17; return st; }

/* k-means of the rows idx[0..n) into k centroids (cent: k*D), labels out. */
static void kmeans(const float *x, const uint32_t *idx, long n, int k, float *cent, int *label, int iters, long sample) {
    for (int c = 0; c < k; c++) memcpy(cent + (size_t)c * D, x + (size_t)idx[rnd() % n] * D, sizeof(float) * D);
    float *sum = malloc(sizeof(float) * (size_t)k * D);
    long *cnt = malloc(sizeof(long) * k);
    float *cn = malloc(sizeof(float) * k);
    for (int it = 0; it <= iters; it++) {
        const int last = it == iters;
        const long m = last ? n : (sample && sample < n ? sample : n);
        memset(sum, 0, sizeof(float) * (size_t)k * D);
        memset(cnt, 0, sizeof(long) * k);
        for (int c = 0; c < k; c++) cn[c] = dot(cent + (size_t)c * D, cent + (size_t)c * D);
        for (long i = 0; i < m; i++) {
            const long ii = last || m == n ? i : (long)(rnd() % n);
            const float *v = x + (size_t)idx[ii] * D;
            int best = 0; float bd = 1e30f;
            for (int c = 0; c < k; c++) {
                const float d2 = cn[c] - 2 * dot(v, cent + (size_t)c * D);
                if (d2 < bd) bd = d2, best = c;
            }
            if (last) label[ii] = best;
            float *s = sum + (size_t)best * D;
            for (int j = 0; j < D; j++) s[j] += v[j];
            cnt[best]++;
        }
        for (int c = 0; c < k; c++) {
            if (!cnt[c]) continue;
            for (int j = 0; j < D; j++) cent[(size_t)c * D + j] = sum[(size_t)c * D + j] / cnt[c];
        }
    }
    free(sum); free(cnt); free(cn);
}

typedef struct Scheme { const char *name; int bits; int resid; int proj; } Scheme;
static const Scheme schemes[] = {
    {"abs 8 bit (now)", 8, 0, 0}, {"abs 8 bit + proj", 8, 0, 1}, {"res 8 bit", 8, 1, 0}, {"res 8 bit + proj", 8, 1, 1},
    {"res 7 bit + proj", 7, 1, 1}, {"res 6 bit + proj", 6, 1, 1}, {"res 6 bit", 6, 1, 0}, {"res 5 bit + proj", 5, 1, 1}, {"res 4 bit + proj", 4, 1, 1},
    {"abs 6 bit + proj", 6, 0, 1}, {"abs 4 bit + proj", 4, 0, 1},
};
enum { NS = sizeof schemes / sizeof schemes[0] };

/* Codes v (or v - c) with `bits` bits at a scale per row; returns the decoded vector in out. */
static void code(const float *v, const float *c, int bits, int resid, float *out) {
    float r[D], mx = 0;
    for (int j = 0; j < D; j++) { r[j] = resid ? v[j] - c[j] : v[j]; if (fabsf(r[j]) > mx) mx = fabsf(r[j]); }
    const int top = (1 << (bits - 1)) - 1;
    const float s = mx / top;
    for (int j = 0; j < D; j++) {
        float qv = s > 0 ? rintf(r[j] / s) : 0;
        if (qv > top) qv = top; if (qv < -top) qv = -top;
        out[j] = (resid ? c[j] : 0) + qv * s;
    }
}

int main(int argc, char **argv) {
    const char *base = argv[1], *qpath = argv[2];
    const long N = argc > 3 ? atol(argv[3]) : 1000000;
    const int NQ = argc > 4 ? atoi(argv[4]) : 100, K = 10, C = 300, SUB = 7;
    int fd = open(base, O_RDONLY);
    const float *x = mmap(NULL, (size_t)N * D * 4, PROT_READ, MAP_PRIVATE, fd, 0);
    fd = open(qpath, O_RDONLY);
    const float *q = mmap(NULL, (size_t)200 * D * 4, PROT_READ, MAP_PRIVATE, fd, 0);
    uint32_t *all = malloc(sizeof(uint32_t) * N);
    for (long i = 0; i < N; i++) all[i] = (uint32_t)i;
    float *cent = malloc(sizeof(float) * C * D);
    int *label = malloc(sizeof(int) * N);
    double t0 = now();
    kmeans(x, all, N, C, cent, label, 4, 30000);
    fprintf(stderr, "k-means(%d): %.1f s\n", C, now() - t0);
    /* members of each cluster */
    long *cn = calloc(C + 1, sizeof(long));
    for (long i = 0; i < N; i++) cn[label[i] + 1]++;
    for (int c = 0; c < C; c++) cn[c + 1] += cn[c];
    uint32_t *mem = malloc(sizeof(uint32_t) * N);
    long *fill = malloc(sizeof(long) * C);
    for (int c = 0; c < C; c++) fill[c] = cn[c];
    for (long i = 0; i < N; i++) mem[fill[label[i]]++] = (uint32_t)i;
    double tot_exact[NS][3] = {{0}}, tot_rows = 0, tot_alpha = 0, tot_width[NS] = {0}, tot_in = 0;
    float *sub = malloc(sizeof(float) * SUB * D), *dec = malloc(sizeof(float) * D);
    for (int qi = 0; qi < NQ; qi++) {
        const float *qv = q + (size_t)qi * D;
        int bc = 0; float bd = -1e30f;
        for (int c = 0; c < C; c++) { float s = dot(qv, cent + (size_t)c * D) / sqrtf(dot(cent + (size_t)c * D, cent + (size_t)c * D)); if (s > bd) bd = s, bc = c; }
        const long n = cn[bc + 1] - cn[bc];
        const uint32_t *ids = mem + cn[bc];
        int *sl = malloc(sizeof(int) * n);
        kmeans(x, ids, n, SUB, sub, sl, 8, 0);
        /* exact cosines, the k-th */
        float *cs = malloc(sizeof(float) * n), *srt = malloc(sizeof(float) * n);
        for (long i = 0; i < n; i++) cs[i] = dot(qv, x + (size_t)ids[i] * D), srt[i] = cs[i];
        for (int a = 0; a < K; a++) { long b = a; for (long i = a + 1; i < n; i++) if (srt[i] > srt[b]) b = i; float t = srt[a]; srt[a] = srt[b]; srt[b] = t; }
        const float kth = srt[K - 1];
        /* is the global top-10 inside this cluster? (the sample: check) */
        tot_rows += n;
        /* order of the walk: lists by q·c_L (nearest first), members by distance to the centroid */
        float qc[SUB], cl[SUB], alpha[SUB];
        int lord[SUB];
        for (int s = 0; s < SUB; s++) { cl[s] = sqrtf(dot(sub + (size_t)s * D, sub + (size_t)s * D)); qc[s] = dot(qv, sub + (size_t)s * D); alpha[s] = qc[s] / cl[s]; lord[s] = s; tot_alpha += alpha[s] / SUB; }
        for (int a = 0; a < SUB; a++) for (int b = a + 1; b < SUB; b++) if (alpha[lord[b]] > alpha[lord[a]]) { int t = lord[a]; lord[a] = lord[b]; lord[b] = t; }
        for (int sc = 0; sc < NS; sc++) {
            const Scheme *S = &schemes[sc];
            float *est = malloc(sizeof(float) * n), *wid = malloc(sizeof(float) * n);
            for (long i = 0; i < n; i++) {
                const float *v = x + (size_t)ids[i] * D, *c = sub + (size_t)sl[i] * D;
                code(v, c, S->bits, S->resid, dec);
                float e2 = 0, t = 0, a = 0;
                for (int j = 0; j < D; j++) { const float e = v[j] - dec[j]; e2 += e * e; t += e * c[j]; a += qv[j] * dec[j]; }
                t /= cl[sl[i]];
                if (S->proj) {
                    const float al = alpha[sl[i]], be = sqrtf(fmaxf(0, 1 - al * al));
                    est[i] = a + al * t;
                    wid[i] = be * sqrtf(fmaxf(0, e2 - t * t));
                } else {
                    est[i] = a;
                    wid[i] = sqrtf(e2);
                }
                tot_width[sc] += wid[i];
            }
            /* (0) ideal: rows whose upper bound on the cosine reaches the final k-th */
            long ideal = 0;
            for (long i = 0; i < n; i++) ideal += est[i] + wid[i] >= kth;
            /* (1) the walk as now: list by list, a heap of exact cosines */
            long ex1 = 0, ex2 = 0;
            float top[K]; int tn = 0;
            for (int o = 0; o < SUB; o++) {
                for (long i = 0; i < n; i++) {
                    if (sl[i] != lord[o]) continue;
                    if (tn == K && est[i] + wid[i] < top[K - 1]) continue;
                    ex1++;
                    int p = tn < K ? tn++ : K - 1;
                    if (p == K - 1 && tn == K && cs[i] <= top[K - 1] && ex1 > K) continue;
                    while (p > 0 && top[p - 1] < cs[i]) { top[p] = top[p - 1]; p--; }
                    top[p] = cs[i];
                }
            }
            /* (2) per list: the best K by estimate first, then the others that can reach */
            tn = 0;
            char *done = calloc(n, 1);
            for (int o = 0; o < SUB; o++) {
                for (int a = 0; a < K; a++) {
                    long b = -1;
                    for (long i = 0; i < n; i++) if (sl[i] == lord[o] && !done[i] && (b < 0 || est[i] > est[b])) b = i;
                    if (b < 0) break;
                    done[b] = 1;
                    if (tn == K && est[b] + wid[b] < top[K - 1]) continue;
                    ex2++;
                    if (tn == K && cs[b] <= top[K - 1]) continue;
                    int p = tn < K ? tn++ : K - 1;
                    while (p > 0 && top[p - 1] < cs[b]) { top[p] = top[p - 1]; p--; }
                    top[p] = cs[b];
                }
                for (long i = 0; i < n; i++) {
                    if (sl[i] != lord[o] || done[i]) continue;
                    if (tn == K && est[i] + wid[i] < top[K - 1]) continue;
                    ex2++;
                    if (tn == K && cs[i] <= top[K - 1]) continue;
                    int p = tn < K ? tn++ : K - 1;
                    while (p > 0 && top[p - 1] < cs[i]) { top[p] = top[p - 1]; p--; }
                    top[p] = cs[i];
                }
            }
            free(done);
            tot_exact[sc][0] += ideal; tot_exact[sc][1] += ex1; tot_exact[sc][2] += ex2;
            free(est); free(wid);
        }
        free(cs); free(srt); free(sl);
    }
    printf("%d queries, %.0f rows in the query's cluster on average, mean alpha (cos of q and list centroid) %.3f\n", NQ, tot_rows / NQ, tot_alpha / NQ);
    printf("%-20s %10s %12s %12s %12s\n", "coding", "width", "ideal", "walk as now", "best K first");
    for (int sc = 0; sc < NS; sc++)
        printf("%-20s %10.5f %12.1f %12.1f %12.1f\n", schemes[sc].name, tot_width[sc] / tot_rows, tot_exact[sc][0] / NQ, tot_exact[sc][1] / NQ, tot_exact[sc][2] / NQ);
    (void)tot_in;
    return 0;
}
