/* Multi-head self-attention in f32, for the kernels of mat8.h without
 * tiles. Included once per instruction set by a file that says first:
 *
 *   VEC_FN            the functions' target attribute
 *   VW, VROWS         numbers per register; rows whose sums (two registers
 *                     each) stay in registers along with three more
 *   VF                a register, and V_LOAD(p) V_STORE(p, v) V_SET1(x)
 *                     V_FMA(a, b, c) = a·b + c, V_SUB V_MUL V_ADD V_MAX
 *                     V_DIV
 *   V_EXP2(y)         2^y for y ≤ 0, relative error ≤ 1e-4
 *   V_TURN(x, step, to, tostep)  the VW × VW numbers at x (rows step
 *                     apart) on their side to `to`
 *
 * It defines att_run, att_room and att_keys (mat8_int.h: attention,
 * keys_room, keys).
 *
 * As in amx_attention.c everything runs sideways: a query is a column, so
 * the softmax works on VW queries at once without adding up across a
 * register. */

enum { NQ = 2 * VW }; /* queries at a time */

/* The room: per head the keys' rows, then the values', each `ld` numbers
 * long (dh up to a multiple of NQ). */
static inline size_t att_ld(int dh) { return ((size_t)dh + NQ - 1) / NQ * NQ; }

static size_t att_room(int T, int H, int heads) { return 2 * (size_t)T * att_ld(H / heads) * (size_t)heads * sizeof(float); }

/* Rows t0 ≤ t < t1 of one head, whose numbers start at K and V. */
static void att_head_keys(float *k, const float *K, const float *V, int T, int H, size_t dh, int t0, int t1) {
    const size_t ld = att_ld((int)dh);
    float *v = k + (size_t)T * ld;
    for (size_t t = (size_t)t0; t < (size_t)t1; t++, K += H, V += H) {
        memcpy(k + t * ld, K, dh * sizeof(float));
        memcpy(v + t * ld, V, dh * sizeof(float));
        for (size_t d = dh; d < ld; d++) k[t * ld + d] = v[t * ld + d] = 0;
    }
}

static void att_keys(void *room, const float *K, const float *V, int T, int H, int heads, int t0, int t1) {
    const size_t dh = (size_t)(H / heads);
    for (size_t h = 0; h < (size_t)heads; h++) {
        att_head_keys((float *)room + 2 * (size_t)T * att_ld((int)dh) * h, K + h * dh, V + h * dh, T, H, dh, t0, t1);
    }
}

#if VROWS == 12
#define ATT_ROWS_(DO) DO(0) DO(1) DO(2) DO(3) DO(4) DO(5) DO(6) DO(7) DO(8) DO(9) DO(10) DO(11)
#else
#define ATT_ROWS_(DO) DO(0) DO(1) DO(2) DO(3) DO(4) DO(5)
#endif

/* Row r of the R × 2·VW numbers at y becomes Σ x[r·xrow + i·xstep] · w[i],
 * i < n (w: rows of 2·VW numbers or more, wstep apart). R is a constant
 * where it is called. */
VEC_FN static inline __attribute__((always_inline)) void att_sums(const float *x, size_t xrow, size_t xstep, const float *w, size_t wstep,
                                                                 int n, float *y, size_t ystep, const int R) {
#define SUM(r) VF a##r = V_SET1(0), b##r = a##r;
    ATT_ROWS_(SUM)
#undef SUM
    for (size_t i = 0; i < (size_t)n; i++, x += xstep, w += wstep) {
        const VF w0 = V_LOAD(w), w1 = V_LOAD(w + VW);
#define SUM(r) \
        if (R > r) { \
            const VF in = V_SET1(x[r * xrow]); \
            a##r = V_FMA(in, w0, a##r); \
            b##r = V_FMA(in, w1, b##r); \
        }
        ATT_ROWS_(SUM)
#undef SUM
    }
#define SUM(r) \
    if (R > r) { \
        V_STORE(y + r * ystep, a##r); \
        V_STORE(y + r * ystep + VW, b##r); \
    }
    ATT_ROWS_(SUM)
#undef SUM
}

/* The same for any number of rows. */
VEC_FN static void att_product(const float *x, size_t xrow, size_t xstep, const float *w, size_t wstep, int n, float *y, size_t ystep, int rows) {
    for (; rows >= VROWS; rows -= VROWS, x += VROWS * xrow, y += VROWS * ystep) att_sums(x, xrow, xstep, w, wstep, n, y, ystep, VROWS);
#define CASE(r) \
    case r + 1: att_sums(x, xrow, xstep, w, wstep, n, y, ystep, r + 1); break;
    switch (rows) { ATT_ROWS_(CASE) }
#undef CASE
}

/* s (T rows of 2·VW numbers): each column's softmax without the division
 * by its sum; inv: 1 / the sums. */
VEC_FN static void att_softmax(float *s, int T, float scale, float *inv) {
    const VF k = V_SET1(scale * 1.44269504088896341f);
    for (int c = 0; c < 2 * VW; c += VW) {
        VF most = V_LOAD(s + c), sum = V_SET1(0);
        for (int t = 1; t < T; t++) most = V_MAX(most, V_LOAD(s + (size_t)t * 2 * VW + c));
        for (int t = 0; t < T; t++) {
            float *at = s + (size_t)t * 2 * VW + c;
            const VF p = V_EXP2(V_MUL(V_SUB(V_LOAD(at), most), k));
            sum = V_ADD(sum, p);
            V_STORE(at, p);
        }
        V_STORE(inv + c, V_DIV(V_SET1(1), sum));
    }
}

VEC_FN static void att_run(const Attention *a, int h0, int h1, int q0, int q1) {
    const int T = a->T, H = a->H, dh = H / a->heads;
    const size_t ld = att_ld(dh), head = 2 * (size_t)T * ld, rows = (size_t)T * NQ;
    /* the queries on their side, the scores, NQ rows of results, the
     * sums, and a head's keys and values */
    float *room = xaligned(sizeof(float) * (2 * ld * NQ + rows + NQ + (a->keys ? 0 : head)), 0);
    float *Qt = room, *C = Qt + ld * NQ, *S = C + ld * NQ, *inv = S + rows, *own = inv + NQ;
    const float scale = 1.0f / sqrtf((float)dh);
    for (int h = h0; h < h1; h++) {
        const size_t off = (size_t)h * (size_t)dh;
        const float *k = a->keys ? (const float *)a->keys + head * (size_t)h : own, *v = k + (size_t)T * ld;
        if (!a->keys) att_head_keys(own, a->K + off, a->V + off, T, H, (size_t)dh, 0, T);
        for (int from = q0; from < q1; from += NQ) {
            const int n = q1 - from < NQ ? q1 - from : NQ;
            const float *q = a->Q + (size_t)(from - q0) * (size_t)H + off;
            if (n == NQ && (size_t)dh == ld) {
                for (size_t c = 0; c < NQ; c += VW) {
                    for (size_t d = 0; d < ld; d += VW) V_TURN(q + c * (size_t)H + d, (size_t)H, Qt + d * NQ + c, NQ);
                }
            } else {
                memset(Qt, 0, sizeof(float) * ld * NQ);
                for (size_t i = 0; i < (size_t)n; i++) {
                    for (size_t d = 0; d < (size_t)dh; d++) Qt[d * NQ + i] = q[i * (size_t)H + d];
                }
            }
            att_product(k, ld, 1, Qt, NQ, dh, S, NQ, T);
            att_softmax(S, T, scale, inv);
            for (size_t d = 0; d < ld; d += NQ) att_product(S, 1, NQ, v + d, ld, T, C + d, ld, n);
            for (size_t i = 0; i < (size_t)n; i++) {
                float *to = a->ctx + ((size_t)(from - q0) + i) * (size_t)H + off, *c = C + i * ld;
                for (size_t d = 0; d < ld; d += VW) V_STORE(c + d, V_MUL(V_LOAD(c + d), V_SET1(inv[i])));
                memcpy(to, c, sizeof(float) * (size_t)dh);
            }
        }
    }
    free(room);
}
