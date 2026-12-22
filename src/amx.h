/* Matrix products on Intel AMX tiles in bf16 (embed method bert_amx):
 * Y = X·Wᵀ + b with W packed once into 16×32 bf16 tiles (pairs of inputs
 * interleaved, the layout TDPBF16PS reads), X rounded to bf16 per product,
 * sums in f32. Only on processors with AMX-BF16 (and AVX-512 BF16 for the
 * conversions) once Linux granted the tile state (amx_ready).
 *
 * Ownership: amx_pack returns a malloc'd AmxMat freed by amx_free;
 * amx_act returns a malloc'd buffer the caller frees. */
#ifndef MINIDB_AMX_H
#define MINIDB_AMX_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct AmxMat AmxMat;

/* True when bf16 products can run here: AVX-512 BF16 at least (checked
 * once); amx_has_tiles: on AMX tiles (else a vdpbf16ps kernel, and
 * amx_attention must not be used). */
bool amx_ready(void);
bool amx_has_tiles(void);

/* W is out × in (a PyTorch Linear weight). NULL when !amx_ready(). */
AmxMat *amx_pack(const float *W, int out, int in);
void amx_free(AmxMat *m);
int amx_out(const AmxMat *m);

/* X (T × in, f32) as the padded bf16 rows a product reads: T rounded up
 * to 16 rows, in to the matrix's 32-wide blocks, zeros in the padding. */
uint16_t *amx_act(const AmxMat *m, const float *X, int T);

/* Y[t][o] = b[o] + X[t]·W[o] for t < T and o0 ≤ o < o1 (o0 a multiple of
 * 16; Y rows are `out` floats apart). Xb from amx_act. */
void amx_linear(const AmxMat *m, const uint16_t *Xb, int T, const float *b, int o0, int o1, float *Y);

/* idx[t] = the first o with the largest Xb[t]·W[o] + b[o] (b may be
 * NULL), for t < T: amx_linear followed by a scan of each row, without
 * writing the sums out (on tiles they are folded as they are made). */
void amx_argmax(const AmxMat *m, const uint16_t *Xb, int T, const float *b, uint32_t *idx);

/* An all-zero input buffer for m (T rows), for amx_linear_gelu. */
uint16_t *amx_act_zero(const AmxMat *m, int T);

/* GELU(X·Wᵀ + b) for outputs o0 ≤ o < o1, rounded to bf16 straight into
 * Yb: the input of the product with next (from amx_act_zero; next's
 * inputs are m's outputs). */
void amx_linear_gelu(const AmxMat *m, const uint16_t *Xb, int T, const float *b, int o0, int o1, const AmxMat *next,
                     uint16_t *Yb);

/* Multi-head self-attention on tiles, softmax(Q·Kᵀ/√dh)·V per head (T × H
 * floats, heads of dh = H/heads columns), scores' exponentials rounded to
 * bf16 for the products, softmax in f32. A call makes the rows q0 ≤ q < q1
 * (Q and ctx start at row q0) of the heads h0 ≤ h < h1.
 *
 * Threads that each have some rows of K and V first put them, as the
 * tiles read them (half the bytes), into a room of amx_keys_room bytes
 * (64-byte aligned) for all: amx_keys with the rows t0 ≤ t < t1 (K and V
 * start at row t0, a multiple of 16; t1 one too, or T). */
typedef struct Attention {
    const float *Q, *K, *V;
    const void *keys; /* the room, else NULL: all of K and V */
    float *ctx;
    int T, H, heads;
} Attention;
void amx_attention(const Attention *a, int h0, int h1, int q0, int q1);
/* The same for a whole short text in f32 (T ≤ 16, heads of dh ≤
 * ATT_SHORT_DH columns, a multiple of 16; K and V all there, no room). */
enum { ATT_SHORT_DH = 64 };
void amx_attention_short(const Attention *a);
size_t amx_keys_room(int T, int H, int heads);
void amx_keys(void *room, const float *K, const float *V, int T, int H, int heads, int t0, int t1);

#endif
