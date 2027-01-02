/* The kernels of mat8.h without tiles or AVX-512: weights and inputs into
 * bytes, and what becomes of a product's sums. Included once per
 * instruction set by a file that has defined what att_kern.h asks for,
 * and:
 *
 *   V_LOADU, V_STOREU  like V_LOAD, V_STORE at any place; V_MIN, V_ABS
 *   V_ABOVE(a, b)      true if any number of a is larger than b's
 *   VI                 a register of VW 32-bit integers, VI_LOAD(p)
 *                      VI_STORE(p, v) VI_SET1(x) VI_ADD VI_MAX
 *   VI_MADD(s, a, b)   s + the sums of a's and b's pairs of 16-bit products
 *   VI_BYTE(v, j)      byte j of each number, with its sign
 *   VI_PAIR(a, b)      a's low halves with b's as the high ones
 *   VI_ROUND(v)        the nearest integers of floats, V_CVT(i) the floats
 *   to_bytes(x, inv, to)  the 16 numbers at x times inv, rounded, as
 *                      bytes −128 … 127 (larger ones are cut off)
 *   to_gelu(g, to)     16 integers as bytes 0 … 255
 *   scale_of(w, n, large)  what 1 stands for in the bytes of an output's
 *                      n weights, the largest `large`
 *   SUM_ROWS, sums_of(x, row, w, quads, start, s, R)
 *                      s[16r + n] = start[n] + Σ x[r·row + i]·w[…] of R ≤
 *                      SUM_ROWS rows with 16 outputs (4·quads inputs, 64
 *                      bytes of weights per 4)
 *   LESS               what it takes off x's bytes (0 … 255): 0, or 128
 *                      with instructions for signed ones
 *   OWN_LAYOUT         the weights lie in the order the file's own lay_out
 *                      and weights_of give them (mat8_neon.c: 8 inputs of an
 *                      output next to each other), not as mat8_int.h says
 */
#define KERN_FN VEC_FN static inline

/* ---- the weights ---- */

VEC_FN static void pack(Mat8 *m, const float *W) {
    const size_t in = (size_t)m->in, wide = (size_t)m->kb * 64;
    int8_t *rows = xaligned(16 * wide, 1);
    uint8_t *ones = xaligned(2 * wide, 0); /* (two rows: with an own layout one is read from both) */
    memset(ones, 1 + LESS, 2 * wide);
    for (size_t ob = 0; ob < (size_t)m->ob; ob++) {
        for (size_t j = 0; j < 16; j++) {
            const size_t o = 16 * ob + j;
            int8_t *to = rows + j * wide;
            m->scale[o] = 0;
            if (o >= (size_t)m->out) {
                memset(to, 0, wide);
                continue;
            }
            const float *w = W + o * in;
            VF most = V_SET1(0), sq = most;
            size_t i = 0;
            for (; i + VW <= in; i += VW) {
                const VF v = V_LOADU(w + i);
                most = V_MAX(most, V_ABS(v));
                sq = V_FMA(v, v, sq);
            }
            _Alignas(64) float a[VW], b[VW];
            V_STORE(a, most);
            V_STORE(b, sq);
            float large = 0, squares = 0;
            for (int k = 0; k < VW; k++) {
                large = a[k] > large ? a[k] : large;
                squares += b[k];
            }
            for (; i < in; i++) {
                large = fabsf(w[i]) > large ? fabsf(w[i]) : large;
                squares += w[i] * w[i];
            }
            const float s = scale_of(w, in, large);
            m->scale[o] = s;
            if (squares > 0) m->noise += s * s / 12 * (float)in / squares / (float)m->out;
            const VF inv = V_SET1(s > 0 ? 1 / s : 0);
            for (i = 0; i + 16 <= in; i += 16) to_bytes(w + i, inv, to + i);
            if (i < in) {
                float last[16] = {0};
                memcpy(last, w + i, (in - i) * sizeof(float));
                to_bytes(last, inv, to + i);
            }
        }
#ifdef OWN_LAYOUT
        lay_out(rows, wide, m->tiles + ob * wide * 16);
#else
        /* 4 bytes at a time on their side */
        const float *from = (const float *)(const void *)rows;
        float *to = (float *)(void *)(m->tiles + ob * wide * 16);
        for (size_t q = 0; q < wide / 4; q += VW) {
            for (size_t j = 0; j < 16; j += VW) V_TURN(from + j * (wide / 4) + q, wide / 4, to + 16 * q + j, 16);
        }
#endif
        _Alignas(64) int32_t s[16];
        static const int32_t start[16];
        sums_of(ones, wide, m->tiles + ob * wide * 16, m->kb * 16, start, s, 1);
        memcpy(m->sum + 16 * ob, s, sizeof s);
    }
    free(rows);
    free(ones);
}

/* ---- the inputs ---- */

VEC_FN static void act_rows(Act8 *a, const float *X) {
    const size_t in = (size_t)a->in, whole = in / 16 * 16;
    for (int t = 0; t < a->T; t++) {
        const float *x = X + (size_t)t * in;
        float last[16] = {0};
        memcpy(last, x + whole, (in - whole) * sizeof(float));
        VF m[4], s[4];
        for (int k = 0; k < 4; k++) m[k] = s[k] = V_SET1(0);
        for (size_t i = 0; i < in; i += 16) {
            const float *at = i < whole ? x + i : last;
            for (int k = 0; k < 16 / VW; k++) { /* (several sums side by side: one would wait for its last addition) */
                const VF v = V_ABS(V_LOADU(at + k * VW));
                m[k] = V_MAX(m[k], v);
                s[k] = V_ADD(s[k], v);
            }
        }
        _Alignas(64) float ms[VW], ss[VW];
        V_STORE(ms, V_MAX(V_MAX(m[0], m[1]), V_MAX(m[2], m[3])));
        V_STORE(ss, V_ADD(V_ADD(s[0], s[1]), V_ADD(s[2], s[3])));
        float most = 0, total = 0;
        for (int k = 0; k < VW; k++) {
            most = ms[k] > most ? ms[k] : most;
            total += ss[k];
        }
        const float cut = CUT * total / (float)in, scale = (most > cut ? cut : most) / 127, inv = scale > 0 ? 1 / scale : 0;
        const VF by = V_SET1(inv), high = V_SET1(cut);
        a->scale[t] = scale;
        uint8_t *to = act8_line(a, t, 0);
        for (size_t i = 0; i < in; i += 16) {
            const float *at = i < whole ? x + i : last;
            if (most > cut) {
                VF v = V_ABS(V_LOADU(at));
                for (int k = VW; k < 16; k += VW) v = V_MAX(v, V_ABS(V_LOADU(at + k)));
                if (V_ABOVE(v, high)) {
                    for (int k = 0; k < 16; k++) {
                        const int n = (int)lrintf(at[k] * inv), over = n > 127 ? n - 127 : n < -128 ? n + 128 : 0;
                        if (over) act8_found(a, t, (int)i + k, over);
                    }
                }
            }
            to_bytes(at, by, (int8_t *)to + i);
        }
        for (size_t i = (in + 15) / 16 * 16; i < (size_t)a->kb * 64; i++) to[i] = 0;
        for (size_t i = 0; i < (size_t)a->kb * 64; i += 8) { /* 128 more in every byte */
            uint64_t v;
            memcpy(&v, to + i, 8);
            v ^= 0x8080808080808080u;
            memcpy(to + i, &v, 8);
        }
    }
}

/* ---- the products ---- */

enum { VS = 16 / VW }; /* registers for 16 outputs */

/* What does not depend on the row when 16 outputs' sums are put out. */
typedef struct Put {
    VF scale[VS], bias[VS];
    VI hot[HOT / 2][VS];
    int c0, n, out; /* the outputs: c0 …, n of them; of all */
} Put;

#ifndef OWN_LAYOUT
/* The weights of input j for the 16 outputs whose tiles start at w. */
KERN_FN void weights_of(const int8_t *w, int j, VI out[VS]) {
    const size_t u = (size_t)j;
    const int32_t *line = (const int32_t *)(const void *)(w + u / 64 * TILE + u % 64 / 4 * 64);
    for (int c = 0; c < VS; c++) out[c] = VI_BYTE(VI_LOAD(line + c * VW), (int)(u % 4));
}
#endif

VEC_FN static Put put_make(const Mat8 *m, const Act8 *a, int cb, const float *b) {
    Put p = {.c0 = 16 * cb, .out = m->out};
    p.n = m->out - p.c0 < 16 ? m->out - p.c0 : 16;
    _Alignas(64) float bias[16] = {0};
    memcpy(bias, b + p.c0, (size_t)p.n * sizeof(float));
    if (a->gelu) {
        for (int n = 0; n < p.n; n++) bias[n] -= (float)m->sum[p.c0 + n] * m->scale[p.c0 + n] * GELU_LOW;
    }
    for (int c = 0; c < VS; c++) {
        p.scale[c] = V_LOADU(m->scale + p.c0 + c * VW);
        p.bias[c] = V_LOAD(bias + c * VW);
    }
    const int8_t *w = m->tiles + (size_t)cb * (size_t)m->kb * TILE;
    for (int k = 0; k < (a->nhot + 1) / 2; k++) {
        VI w0[VS], w1[VS];
        weights_of(w, a->hot[2 * k], w0);
        if (2 * k + 1 < a->nhot) weights_of(w, a->hot[2 * k + 1], w1);
        for (int c = 0; c < VS; c++) p.hot[k][c] = VI_PAIR(w0[c], 2 * k + 1 < a->nhot ? w1[c] : VI_SET1(0));
    }
    return p;
}

/* GELU(x) in units of the next product's inputs, + low: x·Φ(x), with
 * Φ(x) = 0.5 + x·P(x²) for |x| ≤ 3.2 (tools/fit_gelu.py phi: at most an
 * eighth of a unit off), the ends' beyond. */
KERN_FN VF gelu_units(VF x) {
    const VF top = V_SET1(3.2f);
    const VF from = V_MAX(x, V_SET1(-3.2f)), near = V_MIN(from, top), t = V_MUL(near, near);
    VF p = V_FMA(V_SET1(1.324395998e-05f * GELU_UNIT), t, V_SET1(-4.780290183e-04f * GELU_UNIT));
    p = V_FMA(p, t, V_SET1(7.211613934e-03f * GELU_UNIT));
    p = V_FMA(p, t, V_SET1(-6.134302914e-02f * GELU_UNIT));
    p = V_FMA(p, t, V_SET1(3.957133889e-01f * GELU_UNIT));
    p = V_FMA(p, near, V_SET1(0.5f * GELU_UNIT));
    return V_FMA(from, p, V_SET1(GELU_LOW * GELU_UNIT));
}

/* The sums (s) of `rows` rows from t0 on with block cb of the outputs,
 * with what was cut off, the scales and the bias, go to o. */
KERN_FN void __attribute__((always_inline)) put_rows(const Act8 *a, const Put *p, const int32_t *s, int t0, int rows, Out *o, const int pairs,
                                                    const bool gelu) {
    float *y = gelu ? NULL : o->Y + (size_t)t0 * (size_t)p->out + (size_t)p->c0;
    uint8_t *y8 = gelu ? act8_line(o->next, t0, p->c0 / 64) + p->c0 % 64 : NULL;
    for (int i = 0; i < rows; i++, s += 16) {
        VF x[VS];
        const VF scale = V_SET1(a->scale[t0 + i]);
        for (int c = 0; c < VS; c++) {
            VI v = VI_LOAD(s + c * VW);
            for (int k = 0; k < pairs; k++) {
                int32_t by;
                memcpy(&by, a->hotby + (size_t)(t0 + i) * HOT + 2 * k, sizeof by);
                v = VI_MADD(v, p->hot[k][c], VI_SET1(by));
            }
            x[c] = V_FMA(V_MUL(V_CVT(v), scale), p->scale[c], p->bias[c]);
        }
        if (!gelu) {
            _Alignas(64) float last[16];
            float *to = p->n == 16 ? y + i * (ptrdiff_t)p->out : last;
            for (int c = 0; c < VS; c++) V_STOREU(to + c * VW, x[c]);
            if (p->n < 16) memcpy(y + i * (ptrdiff_t)p->out, last, (size_t)p->n * sizeof(float));
            continue;
        }
        _Alignas(64) int32_t g[16];
        uint8_t last[16], *to = p->n == 16 ? y8 + (size_t)i * o->next->row : last;
        bool above = false;
        for (int c = 0; c < VS; c++) {
            const VF u = gelu_units(x[c]);
            above |= V_ABOVE(u, V_SET1(255.49f));
            VI_STORE(g + c * VW, VI_ROUND(u));
        }
        to_gelu(g, to);
        if (p->n < 16) memcpy(y8 + (size_t)i * o->next->row, last, (size_t)p->n);
        for (int n = 0; above && n < p->n; n++) {
            if (g[n] > 255) vec_push(&o->found, ((Extra){t0 + i, p->c0 + n, g[n] - 255}));
        }
    }
}

VEC_FN static void put(const Mat8 *m, const Act8 *a, const Put *p, int32_t *s, int t0, int rows, Out *o) {
    const int8_t *w = m->tiles + (size_t)(p->c0 / 16) * (size_t)m->kb * TILE;
    for (int e = a->first[t0]; e < a->first[t0 + rows]; e++) { /* the few cut off that are not hot */
        const Extra *x = &a->extra[e];
        int32_t *at = s + 16 * (x->t - t0);
        VI v[VS];
        weights_of(w, x->j, v);
        for (int c = 0; c < VS; c++) VI_STORE(at + c * VW, VI_MADD(VI_LOAD(at + c * VW), v[c], VI_SET1(x->by & 0xffff)));
    }
    const int pairs = (a->nhot + 1) / 2;
    if (o->Y) {
        if (pairs == 0) put_rows(a, p, s, t0, rows, o, 0, false);
        else if (pairs == 1) put_rows(a, p, s, t0, rows, o, 1, false);
        else put_rows(a, p, s, t0, rows, o, 2, false);
    } else {
        if (pairs == 0) put_rows(a, p, s, t0, rows, o, 0, true);
        else if (pairs == 1) put_rows(a, p, s, t0, rows, o, 1, true);
        else put_rows(a, p, s, t0, rows, o, 2, true);
    }
}

VEC_FN static void product(const Mat8 *m, const Act8 *a, const float *b, int o0, int o1, Out *o) {
    _Alignas(64) int32_t s[16 * SUM_ROWS], start[16];
    for (int cb = o0 / 16; cb < (o1 + 15) / 16; cb++) {
        /* what the bytes are above the numbers they stand for, times the
         * weights */
        const int off = LESS - (a->gelu ? 0 : 128);
        for (int n = 0; n < 16; n++) start[n] = off * m->sum[16 * cb + n];
        const Put p = put_make(m, a, cb, b);
        const int8_t *w = m->tiles + (size_t)cb * (size_t)m->kb * TILE;
        for (int t = 0; t < a->T; t += SUM_ROWS) {
            const int rows = a->T - t < SUM_ROWS ? a->T - t : SUM_ROWS;
            sums_of(act8_line(a, t, 0), a->row, w, m->kb * 16, start, s, rows);
            put(m, a, &p, s, t, rows, o);
        }
    }
}
