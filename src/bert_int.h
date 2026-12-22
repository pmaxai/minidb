/* What bert.c (loading, f32 and bf16 passes, batches) and bert8.c (the
 * 8-bit pass) share. */
#ifndef MINIDB_BERT_INT_H
#define MINIDB_BERT_INT_H

#include <stdbool.h>
#include <stddef.h>

#include "amx.h"
#include "mat8.h"
#include "bert.h"
#include "safetensors.h"
#include "util.h"

typedef struct BertLayer {
    const float *qw, *qb, *kw, *kb, *vw, *vb, *ow, *ob, *ln1w, *ln1b, *iw, *ib, *o2w, *o2b, *ln2w, *ln2b;
    AmxMat *qa, *ka, *va, *oa, *ia, *o2a;  /* method bert_amx: the weights as bf16 tiles (owned) */
    Mat8 *q8, *k8, *v8, *o8, *i8, *o28; /* methods bert_amx8, bert_int8: in 8 bits (owned; their bytes in tiles8) */
} BertLayer;

struct Bert {
    int layers, heads, hidden, inter, maxpos, ntypes, vocab;
    float eps;
    BertPooling pooling;
    const float *wemb, *pemb, *temb, *elnw, *elnb;
    BertLayer *L;
    VEC(float *) owned;
    SafeTensors st;      /* kept mapped: F32 tensors are used in place */
    bool mapped;
    VEC(const float **) slots; /* fields pointing into the mapping */
    VEC(size_t) counts;        /* their sizes in floats */
    void *tiles8;        /* bert8_room: all layers' 8-bit weights (owned) */
};

/* bert8.c: memory for the 8-bit weights of all layers; layer l's from its
 * floats, into its place there. */
void *bert8_room(const Bert *m);
void bert8_pack(Bert *m, int l);
bool bert8_exact_enough(const Bert *m);
void bert8_free(BertLayer *L);

/* All layers for texts whose rows (lens[b] each, rows in all) follow each
 * other in X, in place. */
void bert8_encode(const Bert *m, float *X, const int *lens, int nb, int rows);

#endif
