#include "newkeys.h"

#include <stdlib.h>
#include <string.h>

#include "keyidx.h"
#include "util.h"

/* Open addressing: the hash's upper half and 1 + the row (0: empty). */
typedef struct Slot {
    uint32_t tag, row1;
} Slot;

struct NewKeys {
    const Table *t;
    Value *const *vals;
    const int64_t *rowids;
    const bool *skip, *same_key, *alone;
    int nkeys;
    size_t cap, added; /* rows [0, added) are in the tables */
    Slot **slot;       /* per key, then the rowids' (made when one is asked for) */
    /* the last row whose hashes were wanted: they are asked for up to three times */
    size_t at;
    uint64_t *hash;
    char *have;        /* per key: 0 not computed, 1 yes, 2 it has a NULL */
};

NewKeys *newkeys_new(const Table *t, size_t n, Value *const *vals, const int64_t *rowids, const bool *skip,
                     const bool *same_key, const bool *alone) {
    NewKeys *nk = xcalloc(1, sizeof *nk);
    *nk = (NewKeys){.t = t, .vals = vals, .rowids = rowids, .skip = skip, .same_key = same_key, .alone = alone, .nkeys = (int)t->keys.len, .cap = 64, .at = SIZE_MAX};
    while (nk->cap < 2 * n) nk->cap *= 2;
    nk->slot = xcalloc((size_t)nk->nkeys + 1, sizeof *nk->slot);
    nk->hash = xcalloc((size_t)nk->nkeys + 1, sizeof *nk->hash);
    nk->have = xcalloc((size_t)nk->nkeys + 1, 1);
    return nk;
}

void newkeys_free(NewKeys *nk) {
    if (!nk) return;
    for (int k = 0; k <= nk->nkeys; k++) free(nk->slot[k]);
    free(nk->slot);
    free(nk->hash);
    free(nk->have);
    free(nk);
}

bool newkeys_hash(NewKeys *nk, int k, size_t i, uint64_t *h) {
    if (k < 0) {
        *h = int_hash(nk->rowids[i]);
        return true;
    }
    if (nk->at != i) {
        memset(nk->have, 0, (size_t)nk->nkeys);
        nk->at = i;
    }
    if (!nk->have[k]) nk->have[k] = key_hash(nk->t, &nk->t->keys.items[k], nk->vals[i], &nk->hash[k]) ? 1 : 2;
    *h = nk->hash[k];
    return nk->have[k] == 1;
}

static bool same(const NewKeys *nk, int k, size_t i, size_t j) {
    if (k < 0) return nk->rowids[i] == nk->rowids[j];
    return keys_equal(nk->t, nk->vals[i], nk->vals[j], &nk->t->keys.items[k]);
}

static void add(NewKeys *nk, int k, size_t j) {
    uint64_t h;
    if (!newkeys_hash(nk, k, j, &h)) return;
    Slot *s = nk->slot[k < 0 ? nk->nkeys : k];
    const uint32_t tag = (uint32_t)(h >> 32);
    size_t i = h & (nk->cap - 1);
    for (; s[i].row1; i = (i + 1) & (nk->cap - 1)) { /* (a skipped row's place is taken over by the row that replaced it) */
        if (s[i].tag == tag && nk->skip && nk->skip[s[i].row1 - 1] && same(nk, k, s[i].row1 - 1, j)) break;
    }
    s[i] = (Slot){tag, (uint32_t)(j + 1)};
}

void newkeys_add(NewKeys *nk, size_t j) {
    for (int k = 0; k < nk->nkeys; k++) {
        if ((nk->same_key && nk->same_key[k]) || (nk->alone && nk->alone[j] && nk->t->keys.items[k].primary)) continue;
        if (!nk->slot[k]) nk->slot[k] = xcalloc(nk->cap, sizeof(Slot));
        add(nk, k, j);
    }
    if (nk->slot[nk->nkeys]) add(nk, -1, j);
    nk->added = j + 1;
}

size_t newkeys_find(NewKeys *nk, int k, size_t i) {
    if (k < 0 && !nk->slot[nk->nkeys]) {
        nk->slot[nk->nkeys] = xcalloc(nk->cap, sizeof(Slot));
        for (size_t j = 0; j < nk->added; j++) {
            if (!nk->skip || !nk->skip[j]) add(nk, -1, j);
        }
    }
    const Slot *s = nk->slot[k < 0 ? nk->nkeys : k];
    uint64_t h;
    size_t best = SIZE_MAX;
    if (!s || !newkeys_hash(nk, k, i, &h)) return best;
    const uint32_t tag = (uint32_t)(h >> 32);
    for (size_t x = h & (nk->cap - 1); s[x].row1; x = (x + 1) & (nk->cap - 1)) {
        const size_t j = s[x].row1 - 1;
        if (s[x].tag == tag && j < best && !(nk->skip && nk->skip[j]) && same(nk, k, i, j)) best = j;
    }
    return best;
}
