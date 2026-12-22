/* Multi-head self-attention on AMX tiles in bf16: see amx.h.
 *
 * Everything runs sideways: a query is a column. For 32 queries at a time
 * K·Qᵀ gives one row of scores per key, so the softmax works on 16 queries
 * at once without adding up across a register, and the exponentials of two
 * keys next to each other are the tile rows the product with V reads. They
 * are not divided by their sum there; the results are, at the end. All
 * numbers of 32 queries stay in the first two cache levels.
 * (Rows of queries, softmax by rows: 40% more time.) */
#include "amx.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "util.h"

#if defined(__x86_64__) && defined(__linux__)
#include <immintrin.h>
#include "amx_simd.h"

#define ATT_FN __attribute__((target("amx-tile,amx-bf16,avx512f,avx512bw,avx512vl,avx512dq,avx512bf16")))
enum { TILE = AMX_TILE_BYTES / 2 }; /* bf16 numbers per tile */

/* 2^y for y ≤ 0, relative error ≤ 8e-5 (a cubic for 2^f, f in [0, 1);
 * bf16 rounds to 2^-9). */
ATT_FN static inline __m512 exp2_neg(__m512 y) {
    y = _mm512_max_ps(y, _mm512_set1_ps(-126.0f));
    const __m512 f = _mm512_reduce_ps(y, _MM_FROUND_TO_NEG_INF | _MM_FROUND_NO_EXC);
    __m512 p = _mm512_fmadd_ps(_mm512_set1_ps(0.07802449f), f, _mm512_set1_ps(0.22606727f));
    p = _mm512_fmadd_ps(p, f, _mm512_set1_ps(0.69583344f));
    p = _mm512_fmadd_ps(p, f, _mm512_set1_ps(0.99992526f));
    return _mm512_scalef_ps(p, y); /* (takes y rounded down) */
}

/* Tiles 0–3 = rows x0, x1 (kb tiles wide, ld numbers apart) times the
 * tiles w0, w1 (x1, w1 may be NULL), stored one after the other per w:
 * x0's 16 rows at s, x1's after them, w1's at s1. */
ATT_FN static inline void product(const uint16_t *x0, const uint16_t *x1, size_t ld, const uint16_t *w0,
                                  const uint16_t *w1, int kb, float *s, float *s1) {
    _tile_zero(0);
    _tile_zero(1);
    _tile_zero(2);
    _tile_zero(3);
    for (int k = 0; k < kb; k++) {
        _tile_loadd(4, x0 + (size_t)k * 32, (long)(ld * 2));
        _tile_loadd(6, w0 + (size_t)k * TILE, 64);
        _tile_dpbf16ps(0, 4, 6);
        if (w1) {
            _tile_loadd(7, w1 + (size_t)k * TILE, 64);
            _tile_dpbf16ps(1, 4, 7);
        }
        if (x1) {
            _tile_loadd(5, x1 + (size_t)k * 32, (long)(ld * 2));
            _tile_dpbf16ps(2, 5, 6);
            if (w1) _tile_dpbf16ps(3, 5, 7);
        }
    }
    _tile_stored(0, s, 64);
    if (w1) _tile_stored(1, s1, 64);
    if (x1) _tile_stored(2, s + 256, 64);
    if (x1 && w1) _tile_stored(3, s1 + 256, 64);
}

/* e^(scale · s) of 16 queries' scores for T keys (a row each) over their
 * largest, as the tiles P (T / 32 of them, a tile row per two keys; what
 * lies past T is left as it is). Returns 1 / the sums. */
ATT_FN static __m512 softmax16(const float *s, int T, float scale, uint16_t *P) {
    __m512 mx = _mm512_load_ps(s);
    for (int t = 1; t < T; t++) mx = _mm512_max_ps(mx, _mm512_load_ps(s + 16 * (size_t)t));
    const __m512 k = _mm512_set1_ps(scale * 1.44269504088896341f), top = _mm512_mul_ps(mx, k);
    const __m512i mix = _mm512_set_epi16(31, 15, 30, 14, 29, 13, 28, 12, 27, 11, 26, 10, 25, 9, 24, 8, 23, 7, 22, 6, 21, 5,
                                         20, 4, 19, 3, 18, 2, 17, 1, 16, 0);
    __m512 sum = _mm512_setzero_ps();
    for (int t = 0; t < T; t += 2) {
        const __m512 a = exp2_neg(_mm512_fmsub_ps(_mm512_load_ps(s + 16 * (size_t)t), k, top));
        __m512 b = _mm512_setzero_ps();
        if (t + 1 < T) b = exp2_neg(_mm512_fmsub_ps(_mm512_load_ps(s + 16 * (size_t)(t + 1)), k, top));
        sum = _mm512_add_ps(sum, _mm512_add_ps(a, b));
        _mm512_store_si512((void *)(P + 16 * (size_t)t), _mm512_permutexvar_epi16(mix, (__m512i)_mm512_cvtne2ps_pbh(b, a)));
    }
    return _mm512_div_ps(_mm512_set1_ps(1), sum);
}

/* The first n numbers of a row. */
ATT_FN static inline __mmask16 first16(int n) { return n >= 16 ? (__mmask16)0xffff : (__mmask16)((1u << n) - 1u); }

ATT_FN static inline void transpose_ps(__m512 r[16]) {
    __m512i t[16];
    for (int i = 0; i < 16; i++) t[i] = _mm512_castps_si512(r[i]);
    amx_transpose16(t);
    for (int i = 0; i < 16; i++) r[i] = _mm512_castsi512_ps(t[i]);
}

/* Where things lie in the room for keys and values: per head, the keys'
 * rows (T up to a multiple of 16, dh up to one of 32), then the values on
 * their side: rows the dims, columns the keys (up to a multiple of 32). */
typedef struct Room {
    int dh, dkb, vob, tkb, tob;
    size_t ldk, ldv, k, head; /* numbers per row, of a head's keys, of a head */
} Room;

static Room room_of(int T, int H, int heads) {
    Room r = {.dh = H / heads, .tkb = (T + 31) / 32, .tob = (T + 15) / 16};
    r.dkb = (r.dh + 31) / 32;
    r.vob = (r.dh + 15) / 16;
    r.ldk = (size_t)r.dkb * 32;
    r.ldv = (size_t)r.tkb * 32;
    r.k = (size_t)r.tob * 16 * r.ldk;
    r.head = r.k + (size_t)r.vob * 16 * r.ldv;
    return r;
}

size_t amx_keys_room(int T, int H, int heads) { return room_of(T, H, heads).head * (size_t)heads * sizeof(uint16_t); }

/* Rows t0 ≤ t < t1 of one head, whose floats start at k and v. */
ATT_FN static void keys(uint16_t *Kb, const float *k, const float *v, int T, int H, const Room r, int t0, int t1) {
    uint16_t *Vb = Kb + r.k;
    for (int t = t0; t < t1; t++) {
        for (int c = 0; c < r.dh; c += 32) {
            _mm512_store_si512((void *)(Kb + (size_t)t * r.ldk + c), amx_pair32(k + (size_t)(t - t0) * (size_t)H + c, r.dh - c));
        }
    }
    if (t1 == T) memset(Kb + (size_t)T * r.ldk, 0, ((size_t)r.tob * 16 - (size_t)T) * r.ldk * sizeof(uint16_t));
    for (int d = 0; d < r.dh; d += 16) {
        const __mmask16 mk = first16(r.dh - d);
        uint16_t *to = Vb + (size_t)d * r.ldv;
        for (int t = t0; t < t1; t += 16) {
            __m512 x[16];
            for (int i = 0; i < 16; i++) {
                x[i] = t + i < t1 ? _mm512_maskz_loadu_ps(mk, v + (size_t)(t + i - t0) * (size_t)H + d) : _mm512_setzero_ps();
            }
            transpose_ps(x);
            for (int i = 0; i < 16; i++) {
                _mm256_store_si256((__m256i *)(void *)(to + (size_t)i * r.ldv + t), (__m256i)_mm512_cvtneps_pbh(x[i]));
            }
        }
        if (t1 == T && r.tob % 2) {
            for (int i = 0; i < 16; i++) {
                _mm256_store_si256((__m256i *)(void *)(to + (size_t)i * r.ldv + r.tob * 16), _mm256_setzero_si256());
            }
        }
    }
}

ATT_FN static void attention(const Attention *a, int h0, int h1, int q0, int q1) {
    const int T = a->T, H = a->H;
    const Room r = room_of(T, H, a->heads);
    const int dh = r.dh, dkb = r.dkb;
    uint16_t *Qt = xaligned(2 * (size_t)dkb * AMX_TILE_BYTES, 0), *Pt = xaligned(2 * (size_t)r.tkb * AMX_TILE_BYTES, 1);
    float *S = xaligned(2 * (size_t)r.tob * AMX_TILE_BYTES, 0), *C = xaligned(2 * (size_t)r.vob * AMX_TILE_BYTES, 0);
    float *S1 = S + (size_t)r.tob * 256, *C1 = C + (size_t)r.vob * 256;
    uint16_t *own = a->keys ? NULL : xaligned(r.head * sizeof(uint16_t), 0); /* one head's */
    const float scale = 1.0f / sqrtf((float)dh);
    amx_tiles_on(16, 16);
    for (int h = h0; h < h1; h++) {
        const size_t off = (size_t)h * (size_t)dh;
        const uint16_t *Kb = own ? own : (const uint16_t *)a->keys + r.head * (size_t)h, *Vb = Kb + r.k;
        if (own) keys(own, a->K + off, a->V + off, T, H, r, 0, T);
        for (int from = q0; from < q1; from += 32) {
            const int nq = from + 16 < q1 ? 2 : 1; /* blocks of 16 queries */
            for (int b = 0; b < nq; b++) {
                for (int c = 0; c < dkb; c++) {
                    __m512i x[16];
                    for (int i = 0; i < 16; i++) {
                        const int q = from + 16 * b + i;
                        x[i] = q < q1 ? amx_pair32(a->Q + (size_t)(q - q0) * (size_t)H + off + 32 * c, dh - 32 * c) : _mm512_setzero_si512();
                    }
                    amx_transpose16(x);
                    uint16_t *qt = Qt + (size_t)(b * dkb + c) * TILE;
                    for (int i = 0; i < 16; i++) _mm512_store_si512((void *)(qt + 32 * i), x[i]);
                }
            }
            const uint16_t *Q1 = nq > 1 ? Qt + (size_t)dkb * TILE : NULL, *P1 = nq > 1 ? Pt + (size_t)r.tkb * TILE : NULL;
            for (int t = 0; t < r.tob; t += 2) {
                const uint16_t *k0 = Kb + (size_t)t * 16 * r.ldk;
                product(k0, t + 1 < r.tob ? k0 + 16 * r.ldk : NULL, r.ldk, Qt, Q1, dkb, S + (size_t)t * 256, S1 + (size_t)t * 256);
            }
            __m512 inv[2];
            inv[0] = softmax16(S, T, scale, Pt);
            if (nq > 1) inv[1] = softmax16(S1, T, scale, Pt + (size_t)r.tkb * TILE);
            for (int d = 0; d < r.vob; d += 2) {
                const uint16_t *v0 = Vb + (size_t)d * 16 * r.ldv;
                product(v0, d + 1 < r.vob ? v0 + 16 * r.ldv : NULL, r.ldv, Pt, P1, r.tkb, C + (size_t)d * 256, C1 + (size_t)d * 256);
            }
            for (int b = 0; b < nq; b++) {
                for (int d = 0; d < r.vob; d++) {
                    const float *c = (b ? C1 : C) + (size_t)d * 256;
                    __m512 x[16];
                    for (int i = 0; i < 16; i++) x[i] = _mm512_mul_ps(_mm512_load_ps(c + 16 * i), inv[b]);
                    transpose_ps(x);
                    for (int i = 0; i < 16 && from + 16 * b + i < q1; i++) {
                        float *to = a->ctx + (size_t)(from + 16 * b + i - q0) * (size_t)H + off + 16 * d;
                        _mm512_mask_storeu_ps(to, first16(dh - 16 * d), x[i]);
                    }
                }
            }
        }
    }
    _tile_release();
    free(own);
    free(Qt);
    free(Pt);
    free(S);
    free(C);
}

void amx_keys(void *room, const float *K, const float *V, int T, int H, int heads, int t0, int t1) {
    const Room r = room_of(T, H, heads);
    for (int h = 0; h < heads && t0 < t1; h++) {
        const size_t off = (size_t)h * (size_t)r.dh;
        keys((uint16_t *)room + r.head * (size_t)h, K + off, V + off, T, H, r, t0, t1);
    }
}

void amx_attention(const Attention *a, int h0, int h1, int q0, int q1) {
    if (h0 < h1 && q0 < q1) attention(a, h0, h1, q0, q1);
}

/* A short text in f32: each head's keys turned sideways, one register lane
 * a key, so a query's scores are dh multiply-adds and its softmax one
 * register (no tiles, no bf16, nothing allocated). */
ATT_FN void amx_attention_short(const Attention *a) {
    const int T = a->T, H = a->H, dh = H / a->heads;
    const __mmask16 live = (__mmask16)((1u << T) - 1);
    const __m512 scale = _mm512_set1_ps((float)(1.4426950408889634 / sqrt((double)dh))); /* (exp2 of log2(e) · x) */
    _Alignas(64) float kt[ATT_SHORT_DH * 16], p[16];
    memset(kt, 0, sizeof kt); /* (the lanes past T are masked off, but read) */
    for (int h = 0; h < a->heads; h++) {
        const size_t off = (size_t)h * (size_t)dh;
        for (int j = 0; j < T; j++) {
            const float *k = a->K + (size_t)j * (size_t)H + off;
            for (int d = 0; d < dh; d++) kt[d * 16 + j] = k[d];
        }
        for (int i = 0; i < T; i++) {
            const float *q = a->Q + (size_t)i * (size_t)H + off;
            __m512 s0 = _mm512_setzero_ps(), s1 = s0, s2 = s0, s3 = s0; /* (four chains: dh multiply-adds in a row would wait) */
            for (int d = 0; d < dh; d += 4) {
                s0 = _mm512_fmadd_ps(_mm512_set1_ps(q[d]), _mm512_load_ps(kt + d * 16), s0);
                s1 = _mm512_fmadd_ps(_mm512_set1_ps(q[d + 1]), _mm512_load_ps(kt + (d + 1) * 16), s1);
                s2 = _mm512_fmadd_ps(_mm512_set1_ps(q[d + 2]), _mm512_load_ps(kt + (d + 2) * 16), s2);
                s3 = _mm512_fmadd_ps(_mm512_set1_ps(q[d + 3]), _mm512_load_ps(kt + (d + 3) * 16), s3);
            }
            const __m512 s = _mm512_mul_ps(_mm512_add_ps(_mm512_add_ps(s0, s1), _mm512_add_ps(s2, s3)), scale);
            const float mx = _mm512_mask_reduce_max_ps(live, s);
            const __m512 e = _mm512_maskz_mov_ps(live, exp2_neg(_mm512_sub_ps(s, _mm512_set1_ps(mx))));
            _mm512_store_ps(p, e);
            const __m512 inv = _mm512_set1_ps(1.0f / _mm512_reduce_add_ps(e));
            float *out = a->ctx + (size_t)i * (size_t)H + off;
            for (int c = 0; c < dh; c += 16) {
                __m512 acc = _mm512_setzero_ps();
                for (int j = 0; j < T; j++) acc = _mm512_fmadd_ps(_mm512_set1_ps(p[j]), _mm512_loadu_ps(a->V + (size_t)j * (size_t)H + off + (size_t)c), acc);
                _mm512_storeu_ps(out + c, _mm512_mul_ps(acc, inv));
            }
        }
    }
}
#else
size_t amx_keys_room(int T, int H, int heads) { return (void)T, (void)H, (void)heads, 0; }
void amx_keys(void *room, const float *K, const float *V, int T, int H, int heads, int t0, int t1) {
    (void)room, (void)K, (void)V, (void)T, (void)H, (void)heads, (void)t0, (void)t1;
}
void amx_attention(const Attention *a, int h0, int h1, int q0, int q1) { (void)a, (void)h0, (void)h1, (void)q0, (void)q1; }
void amx_attention_short(const Attention *a) { (void)a; }
#endif
