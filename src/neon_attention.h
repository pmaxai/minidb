/* Multi-head self-attention in bf16 with NEON's matrix products (BFMMLA,
 * ARMv8.6, optional from 8.2 on): amx.h's amx_attention, amx_keys_room and
 * amx_keys for ARM64, four times the products an instruction of f32. Only
 * where neon_has_bf16 (neon.h). The results are within some 1e-5 (share of
 * the squares) of those in f32. t0 of neon_keys is a multiple of 8, t1 too
 * or T. Nothing is kept: the room is the caller's. */
#ifndef MINIDB_NEON_ATTENTION_H
#define MINIDB_NEON_ATTENTION_H

#include "amx.h"

void neon_attention(const Attention *a, int h0, int h1, int q0, int q1);
size_t neon_keys_room(int T, int H, int heads);
void neon_keys(void *room, const float *K, const float *V, int T, int H, int heads, int t0, int t1);

#endif
