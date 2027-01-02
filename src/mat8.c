/* 8-bit products, what all kernels share: see mat8.h, mat8_int.h. */
#include "mat8.h"

#include <stdlib.h>
#include <string.h>

#include "mat8_int.h"

static const Mat8Ops *ops;

void mat8_free(Mat8 *m) {
    if (!m) return;
    free(m->scale);
    free(m->sum);
    free(m);
}

void act8_free(Act8 *a) {
    if (!a) return;
    free(a->x);
    free(a->scale);
    vec_free(&a->found);
    pthread_mutex_destroy(&a->mu);
    free(a->extra);
    free(a->first);
    free(a->hotby);
    free(a->count);
    free(a);
}

Act8 *act8_make(int T, int in, bool gelu) {
    Act8 *a = xcalloc(1, sizeof *a);
    a->in = in;
    a->gelu = gelu;
    a->kb = (in + 63) / 64;
    a->row = ops->tiles ? 64 : (size_t)a->kb * 64;
    a->col = ops->tiles ? TILE : 64;
    a->x = xaligned(((size_t)T + 15) / 16 * (size_t)a->kb * TILE + 64, 0);
    a->scale = xmalloc(sizeof(float) * (size_t)(T + 1));
    a->first = xmalloc(sizeof(int) * (size_t)(T + 1));
    a->hotby = xmalloc(sizeof(int16_t) * HOT * (size_t)(T + 1));
    a->count = xcalloc((size_t)in, sizeof(int));
    pthread_mutex_init(&a->mu, NULL);
    return a;
}

/* T rows are coming. */
void act8_begin(Act8 *a, int rows) {
    a->T = rows;
    a->found.len = 0;
    for (int t = rows; ops->tiles && rows > FEW && t % 16; t++) {
        for (int k = 0; k < a->kb; k++) memset(act8_line(a, t, k), 0, 64);
    }
    if (a->gelu) {
        for (int t = 0; t < rows; t++) {
            a->scale[t] = 1 / GELU_UNIT;
            if (a->in % 64) memset(act8_line(a, t, a->kb - 1), 0, 64); /* (products write only what there is) */
        }
    }
}

/* 16-bit products take 16-bit numbers: a larger one is several. */
void act8_found(Act8 *a, int t, int j, int by) {
    enum { MOST = 32767 };
    for (; by > MOST; by -= MOST) vec_push(&a->found, ((Extra){t, j, MOST}));
    for (; by < -MOST; by += MOST) vec_push(&a->found, ((Extra){t, j, -MOST}));
    vec_push(&a->found, ((Extra){t, j, by}));
}

/* What was cut off, ready for the products: the inputs cut off in an
 * eighth of the rows or more per row, the others in lists. */
void act8_end(Act8 *a) {
    if (ops->laid) ops->laid(a);
    const int T = a->T;
    const size_t n = a->found.len;
    const Extra *f = a->found.items;
    a->nhot = 0;
    memset(a->first, 0, sizeof(int) * (size_t)(T + 1));
    if (!n) return;
    if (n > a->cap) {
        a->cap = 2 * n;
        a->extra = xrealloc(a->extra, a->cap * sizeof *a->extra);
    }
    for (size_t i = 0; i < n; i++) a->count[f[i].j]++;
    for (size_t i = 0; i < n && a->nhot < HOT; i++) {
        int *c = &a->count[f[i].j];
        if (*c >= 2 && *c * 8 >= T) { /* −k: hot, number k − 1 */
            a->hot[a->nhot++] = f[i].j;
            *c = -a->nhot;
        }
    }
    if (a->nhot) memset(a->hotby, 0, sizeof(int16_t) * HOT * (size_t)T);
    for (size_t i = 0; i < n; i++) {
        const int c = a->count[f[i].j];
        int16_t *h = c < 0 ? &a->hotby[(size_t)f[i].t * HOT + (size_t)(-c - 1)] : NULL;
        if (!h || *h) a->first[f[i].t + 1]++; /* (a number in several parts: one hot) */
        else *h = (int16_t)f[i].by;
    }
    for (int t = 0; t < T; t++) a->first[t + 1] += a->first[t];
    if (a->nhot) memset(a->hotby, 0, sizeof(int16_t) * HOT * (size_t)T);
    for (size_t i = 0; i < n; i++) {
        const int c = a->count[f[i].j];
        int16_t *h = c < 0 ? &a->hotby[(size_t)f[i].t * HOT + (size_t)(-c - 1)] : NULL;
        if (!h || *h) a->extra[a->first[f[i].t]++] = f[i];
        else *h = (int16_t)f[i].by;
    }
    for (int t = T; t > 0; t--) a->first[t] = a->first[t - 1];
    a->first[0] = 0;
    for (size_t i = 0; i < n; i++) a->count[f[i].j] = 0;
}


/* ---- the kernels ---- */

bool mat8_ready(bool tiles) {
    if (ops) return true;
    const char *env = getenv("MINIDB_INT8_ISA"); /* (for measurements) */
    const Mat8Ops *o = NULL;
    if (tiles) o = mat8_tiles();
    if (!o && (!env || strcmp(env, "avx512") == 0)) o = mat8_avx512();
    if (!o) o = mat8_avx2();
    if (!o && (!env || strcmp(env, "sdot") != 0)) o = mat8_i8mm(tiles);
    if (!o) o = mat8_neon();
    ops = o;
    return ops != NULL;
}

void mat8_use(const Mat8Ops *o) { ops = o; }

float mat8_noise(const Mat8 *m) { return m->noise; }

size_t mat8_room(int out, int in) { return (size_t)((out + 15) / 16) * (size_t)((in + 63) / 64) * TILE; }

Mat8 *mat8_pack(const float *W, int out, int in, void *room) {
    if (!ops || out <= 0 || in <= 0) return NULL;
    Mat8 *m = xcalloc(1, sizeof *m);
    m->out = out;
    m->in = in;
    m->ob = (out + 15) / 16;
    m->kb = (in + 63) / 64;
    m->tiles = room;
    m->scale = xmalloc(sizeof(float) * 16 * (size_t)m->ob);
    m->sum = xmalloc(sizeof(int32_t) * 16 * (size_t)m->ob);
    ops->pack(m, W);
    return m;
}

void act8_fill(Act8 *a, const float *X, int rows) {
    act8_begin(a, rows);
    ops->rows(a, X);
    act8_end(a);
}

void mat8_linear(const Mat8 *m, const Act8 *a, const float *b, int o0, int o1, float *Y) {
    Out o = {.Y = Y};
    if (o0 < o1 && a->T > 0) ops->product(m, a, b, o0, o1, &o);
}

void mat8_linear_gelu(const Mat8 *m, const Act8 *a, const float *b, int o0, int o1, Act8 *next) {
    Out o = {.next = next};
    if (o0 < o1 && a->T > 0) ops->product(m, a, b, o0, o1, &o);
    if (o.found.len) {
        pthread_mutex_lock(&next->mu);
        for (size_t i = 0; i < o.found.len; i++) act8_found(next, o.found.items[i].t, o.found.items[i].j, o.found.items[i].by);
        pthread_mutex_unlock(&next->mu);
    }
    vec_free(&o.found);
}

void mat8_attention(const Attention *a, int h0, int h1, int q0, int q1) { ops->attention(a, h0, h1, q0, q1); }
size_t mat8_keys_room(int T, int H, int heads) { return ops->keys_room(T, H, heads); }
void mat8_keys(void *room, const float *K, const float *V, int T, int H, int heads, int t0, int t1) {
    ops->keys(room, K, V, T, H, heads, t0, t1);
}
