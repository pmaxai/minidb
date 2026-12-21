/* What bert.c (loading, f32 and bf16 passes, batches) and bert8.c (the
 * 8-bit pass) share. */
#ifndef MINIDB_BERT_INT_H
#define MINIDB_BERT_INT_H

#include <stdbool.h>
#include <stddef.h>

#include "amx.h"
#include "amx8.h"
#include "bert.h"
#include "safetensors.h"
#include "util.h"

typedef struct BertLayer {
    const float *qw, *qb, *kw, *kb, *vw, *vb, *ow, *ob, *ln1w, *ln1b, *iw, *ib, *o2w, *o2b, *ln2w, *ln2b;
    AmxMat *qa, *ka, *va, *oa, *ia, *o2a;  /* method bert_amx: the weights as bf16 tiles (owned) */
    Amx8Mat *q8, *k8, *v8, *o8, *i8, *o28; /* method bert_amx8: as 8-bit tiles (owned) */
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
};

/* bert8.c: layer L of texts whose rows (lens[b] each, rows in all) follow
 * each other in X, in place. w is NULL at first and kept between layers
 * (freed by work8_free): room for some rows of every step. */
typedef struct Work8 Work8;
void bert8_layer(const Bert *m, const BertLayer *L, float *X, const int *lens, int nb, int rows, Work8 **w);
void work8_free(Work8 *w);

#endif
