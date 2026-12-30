/* Copies of lookups' values made at once: see lookupfill.h. */
#include "lookupfill.h"

#include <stdlib.h>

#include "exec_int.h"
#include "util.h"

/* All of a column's copy. */
static ColCache *whole_copy(Table *t, int col) {
    ColCache *c = cc_get(t, col);
    if (!c) return NULL;
    cc_first_fill(c, t);
    for (size_t b = 0; b < cc_nblocks(c->n); b++) cc_block(c, t, b);
    return c;
}

static bool only(const ColCache *c, size_t n, const bool allowed[8]) {
    size_t bad = 0;
    for (size_t i = 0; i < n; i++) bad += !allowed[c->kind[i] & 7];
    return !bad;
}

static const bool ints[8] = {true, true}, no_text[8] = {true, true, true, true};

/* The table's rows by their rowid or, if by >= 0, by that column. */
static bool step_keys(LookupStep *s, Table *t, int by) {
    enum { WIDE = 8, FEW = 4096 };
    const size_t n = t->rows.len;
    if (!n) return true; /* (range 0: no row for any key) */
    const ColCache *k = by < 0 ? NULL : whole_copy(t, by);
    if (by >= 0 && (!k || !only(k, n, ints))) return false;
    int64_t lo = INT64_MAX, hi = INT64_MIN;
    if (k) {
        for (size_t i = 0; i < n; i++) {
            if (k->kind[i]) lo = k->iv[i] < lo ? k->iv[i] : lo, hi = k->iv[i] > hi ? k->iv[i] : hi;
        }
        if (hi < lo) return true;
    } else {
        lo = t->rows.items[0]->rowid, hi = t->rows.items[n - 1]->rowid; /* (ascending) */
    }
    const uint64_t last = (uint64_t)hi - (uint64_t)lo;
    if (last >= (uint64_t)n * WIDE + FEW) return false;
    s->first = lo;
    s->range = last + 1;
    if (!k && last + 1 == n) return true;
    s->at = xcalloc(s->range, sizeof *s->at);
    for (size_t i = 0; i < n; i++) {
        if (k && !k->kind[i]) continue;
        uint32_t *at = &s->at[(uint64_t)(k ? k->iv[i] : t->rows.items[i]->rowid) - (uint64_t)lo];
        if (*at) return false; /* (not one each: never so) */
        *at = (uint32_t)i + 1;
    }
    return true;
}

/* Lookup e as the steps f->n …; the innermost one comes first. as: the
 * column to take in its place (OWN: its own), KEY: it is the key of another. */
enum { OWN = -1, KEY = -2 };
static bool steps_of(LookupFill *f, const Expr *e, size_t rows, int as) {
    if (e->kind != EX_LOOKUP || !e->dim || e->coll) return false;
    const DimRef *d = e->dim;
    Table *t = d->t;
    if (d->hits || d->of || t->origin || t->fts || t->stream || t->unsorted || t->version != d->version || t->rows.len > rows * 2) return false;
    if (e->a->kind == EX_COLUMN) f->col = e->a->col;
    else if (!steps_of(f, e->a, rows, KEY)) return false;
    if (f->n == LOOKUP_STEPS) return false;
    LookupStep *s = &f->step[f->n++];
    *s = (LookupStep){0};
    if (!step_keys(s, t, d->by)) return false;
    const bool last = as != KEY;
    const int col = as >= 0 ? as : d->col < t->ncols ? d->col : d->by < 0 ? -1 : t->ipk;
    if (col < 0) return d->by < 0;
    const ColCache *v = s->value = whole_copy(t, col);
    if (!v) return false;
    if (last && v->i2) f->keys_told = !__atomic_load_n(&v->long_key, __ATOMIC_RELAXED) && !__atomic_load_n(&v->nul_key, __ATOMIC_RELAXED);
    return last ? v->i2 || only(v, v->n, no_text) : only(v, v->n, ints);
}

bool lookup_fill_ready(LookupFill *f, const ColCache *c, const Table *t) {
    *f = (LookupFill){.keys_told = true};
    const Expr *e = computed_expr(c->of), *by;
    if (e->kind == EX_LOOKUP) {
        if (steps_of(f, e, t->rows.len, OWN)) return true;
    } else {
        const int as = computed_beside(c->of, &by);
        f->else_all = true;
        if (as >= 0 && steps_of(f, by, t->rows.len, as)) return true;
    }
    lookup_fill_free(f);
    return false;
}

void lookup_fill_free(LookupFill *f) {
    for (int i = 0; i < f->n; i++) free(f->step[i].at);
    f->n = 0;
}

void lookup_fill_block(const LookupFill *f, ColCache *c, const Table *t, size_t b, ComputedRun *own) {
    enum { AHEAD = 24 };
    const size_t lo = b * CC_B, hi = lo + CC_B < c->n ? lo + CC_B : c->n;
    Row *const *items = t->rows.items;
    const ColCache *from = f->step[f->n - 1].value;
    size_t none = (size_t)-1; /* a row without a partner (else_all) */
    unsigned kinds = 0;       /* those there are, as bits */
    for (size_t i = lo; i < hi; i++) {
        if (i + AHEAD < hi) __builtin_prefetch(items[i + AHEAD], 1), __builtin_prefetch(&items[i + AHEAD]->vals[f->col]);
        Row *r = items[i];
        const Value *v = &r->vals[f->col];
        if (v->type != VT_INT && v->type != VT_NULL) {
            cc_read(c, i, r, own);
            continue;
        }
        uint8_t kind = v->type == VT_INT;
        int64_t k = kind ? v->u.i : 0;
        size_t at = 0;
        int j = 0;
        for (; j < f->n && kind; j++) {
            const LookupStep *s = &f->step[j];
            const uint64_t x = (uint64_t)k - (uint64_t)s->first;
            at = x >= s->range ? 0 : s->at ? s->at[x] : (size_t)x + 1;
            kind = !at ? 0 : s->value ? s->value->kind[at - 1] : 1;
            if (kind && s->value) k = s->value->iv[at - 1];
        }
        const bool lone = f->else_all && (j < f->n || !at), alike = lone && none != (size_t)-1;
        if (lone && !alike) {
            cc_read(c, i, r, own);
            none = i;
            continue;
        }
        row_ref(r);
        if (c->rows[i]) row_unref(c->rows[i]);
        c->rows[i] = r;
        c->kind[i] = kind;
        c->iv[i] = kind ? k : 0;
        c->i8[i] = kind == 1 && k >= -128 && k <= 127 ? (int8_t)k : 0;
        c->i16[i] = kind == 1 && k >= INT16_MIN && k <= INT16_MAX ? (int16_t)k : 0;
        if (kind == 4 && c->i2) c->i2[i] = from->i2[at - 1], c->th[i] = from->th[at - 1];
        if (alike) {
            c->kind[i] = c->kind[none], c->iv[i] = c->iv[none], c->i8[i] = c->i8[none], c->i16[i] = c->i16[none];
            if (c->i2) c->i2[i] = c->i2[none], c->th[i] = c->th[none];
        }
        kinds |= 1u << kind;
    }
    const bool other = kinds & (1u << 3 | 1u << CC_UNKNOWN);
    if (other || kinds & 1u << 4) computed_saw(c->of, other || !f->keys_told);
    if (kinds & 1u << 4) { /* (what holds for all the texts of the column does for these) */
        if (__atomic_load_n(&from->long_text, __ATOMIC_RELAXED)) __atomic_store_n(&c->long_text, true, __ATOMIC_RELAXED);
        if (__atomic_load_n(&from->long_key, __ATOMIC_RELAXED)) __atomic_store_n(&c->long_key, true, __ATOMIC_RELAXED);
        if (__atomic_load_n(&from->nul_key, __ATOMIC_RELAXED)) __atomic_store_n(&c->nul_key, true, __ATOMIC_RELAXED);
    }
    cc_block_done(c, t, b);
}
