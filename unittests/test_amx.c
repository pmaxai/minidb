/* amx_argmax (fused on tiles) against amx_linear + a scan of each row:
 * the same index for every row, ties to the first column. Passes
 * trivially where the processor has no AMX / AVX-512 BF16. */
#include "amx.h"

#include <stdio.h>
#include <stdlib.h>

static int failures = 0;

static float rnd(unsigned *s) {
    *s = *s * 1103515245u + 12345u;
    return (float)((*s >> 8) & 0xFFFF) / 65536.0f - 0.5f;
}

static void one(int out, int in, int T, bool bias, bool ties, unsigned seed) {
    float *W = malloc(sizeof(float) * (size_t)out * (size_t)in), *X = malloc(sizeof(float) * (size_t)T * (size_t)in);
    float *b = malloc(sizeof(float) * (size_t)out), *Y = malloc(sizeof(float) * (size_t)T * (size_t)out);
    for (int i = 0; i < out * in; i++) W[i] = rnd(&seed);
    if (ties) { /* equal rows: equal sums in different lanes and blocks */
        for (int o = 1; o < out; o += 3) {
            for (int i = 0; i < in; i++) W[o * in + i] = W[(o / 7) * in + i];
        }
    }
    for (int i = 0; i < T * in; i++) X[i] = rnd(&seed);
    for (int o = 0; o < out; o++) b[o] = ties ? 0.0f : rnd(&seed);
    AmxMat *m = amx_pack(W, out, in);
    if (m) {
        uint16_t *Xb = amx_act(m, X, T);
        uint32_t *idx = malloc(sizeof(uint32_t) * (size_t)T);
        amx_argmax(m, Xb, T, bias ? b : NULL, idx);
        amx_linear(m, Xb, T, bias ? b : NULL, 0, out, Y);
        for (int t = 0; t < T; t++) {
            const float *y = Y + (size_t)t * (size_t)out;
            uint32_t best = 0;
            for (int o = 1; o < out; o++) {
                if (y[o] > y[best]) best = (uint32_t)o;
            }
            if (idx[t] != best) {
                fprintf(stderr, "argmax out %d in %d T %d row %d: %u, scan %u\n", out, in, T, t, idx[t], best);
                failures++;
                break;
            }
        }
        free(idx);
        free(Xb);
        amx_free(m);
    }
    free(W);
    free(X);
    free(b);
    free(Y);
}

int main(void) {
    int shapes[][3] = {{894, 384, 64}, {894, 384, 37}, {17, 33, 5}, {1, 8, 3}, {16, 32, 16},
                       {48, 64, 100}, {31, 384, 64}, {300, 100, 130}};
    for (size_t i = 0; i < sizeof shapes / sizeof shapes[0]; i++) {
        for (int v = 0; v < 4; v++) one(shapes[i][0], shapes[i][1], shapes[i][2], v & 1, v & 2, 7u + (unsigned)i);
    }
    if (!amx_ready()) printf("(no AMX here: amx_argmax not exercised)\n");
    return failures ? 1 : 0;
}
