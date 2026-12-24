/* The semi-join filter of a join's outermost table (access_plan_semi, see
 * exec_int.h).
 * A level-0 row passes when, for some part, its column col0 holds a value
 * that the part's level holds in its ON column. Used only when that
 * equality is plain numeric equality: col0 has numeric affinity (so
 * `colk = col0` converts nothing that is a number, and a TEXT value in
 * col0 never equals a number) and every value of the level's column is
 * INTEGER, REAL or NULL. Numbers hash by value: integral reals as their
 * integer, so 5 and 5.0 meet. */
#include "colcache.h"
#include "exec_int.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static bool num_aff(int a) { return a == AFF_NUMERIC || a == AFF_INTEGER || a == AFF_REAL; }

typedef struct SemiPart {
    int col0;          /* level-0 column, -1 = rowid */
    uint64_t *keys;    /* open addressing, mask + 1 slots */
    uint8_t *tag;      /* 0 empty, 1 integer key, 2 bits of a non-integral real */
    size_t mask;
} SemiPart;

struct SemiFilter {
    SemiPart *parts;
    int n;
};

typedef VEC(SemiPart) SemiParts;

/* The hashed form of a number: false for anything else (never equal). */
static bool semi_key(Value v, uint64_t *key, uint8_t *tag) {
    if (v.type == VT_INT) {
        *key = (uint64_t)v.u.i;
        *tag = 1;
        return true;
    }
    if (v.type != VT_REAL) return false;
    double r = v.u.r;
    if (r >= -9223372036854775808.0 && r < 9223372036854775808.0) {
        int64_t i = (int64_t)r;
        if ((double)i == r) {
            *key = (uint64_t)i;
            *tag = 1;
            return true;
        }
    }
    memcpy(key, &r, sizeof r);
    *tag = 2;
    return true;
}

static size_t semi_slot(const SemiPart *p, uint64_t key, uint8_t tag) {
    return (size_t)(((key ^ tag) * 0x9E3779B97F4A7C15ull) >> 17) & p->mask;
}

static bool semi_has(const SemiPart *p, uint64_t key, uint8_t tag) {
    for (size_t i = semi_slot(p, key, tag); p->tag[i]; i = (i + 1) & p->mask) {
        if (p->keys[i] == key && p->tag[i] == tag) return true;
    }
    return false;
}

static void semi_add(SemiPart *p, uint64_t key, uint8_t tag) {
    size_t i = semi_slot(p, key, tag);
    for (; p->tag[i]; i = (i + 1) & p->mask) {
        if (p->keys[i] == key && p->tag[i] == tag) return;
    }
    p->keys[i] = key;
    p->tag[i] = tag;
}

static Value row_col(const Row *r, const Table *t, int c) {
    return c == t->ncols ? v_int(r->rowid) : r->vals[c];
}

/* Column c (rowid = ncols) of level k for an `IS NOT NULL` operand. */
static int notnull_level(const SourceList *sl, const Expr *e) {
    if (e->kind != EX_BINARY || e->op != OP_ISNOT || e->b->kind != EX_LITERAL || e->b->lit.type != VT_NULL) return -1;
    for (int k = 1; k < sl->n; k++) {
        if (access_level_col(sl, k, e->a) >= 0) return k;
    }
    return -1;
}

static bool numeric_col0(const SourceList *sl, const Expr *e, int c0) {
    const Table *t = sl->src[0].t;
    return c0 == t->ncols || c0 == t->ipk || num_aff(e->aff);
}

/* The part for level k: an AND-term `colk = col0` of its ON. */
static bool semi_part(Scan *sc, int k, const Expr *on, SemiPart *out) {
    if (!on) return false;
    if (on->kind == EX_BINARY && on->op == OP_AND) {
        return semi_part(sc, k, on->a, out) || semi_part(sc, k, on->b, out);
    }
    if (on->kind != EX_BINARY || on->op != OP_EQ || on->coll) return false;
    const SourceList *sl = sc->sl;
    for (int side = 0; side < 2; side++) {
        const Expr *ek = side ? on->b : on->a, *e0 = side ? on->a : on->b;
        int ck = access_level_col(sl, k, ek), c0 = access_level_col(sl, 0, e0);
        if (ck < 0 || c0 < 0 || !numeric_col0(sl, e0, c0)) continue;
        const Table *t = sl->src[k].t;
        size_t cap = 16;
        while (cap < t->rows.len * 2 + 2) cap *= 2;
        SemiPart p = {c0 == sl->src[0].t->ncols ? -1 : c0, arena_alloc_raw(sc->ctx->arena, cap * sizeof(uint64_t)), arena_alloc(sc->ctx->arena, cap),
                      cap - 1};
        for (size_t i = 0; i < t->rows.len; i++) {
            Value v = row_col(t->rows.items[i], t, ck);
            uint64_t key;
            uint8_t tag;
            if (v.type == VT_NULL) continue;
            if (!semi_key(v, &key, &tag)) return false; /* not only numbers */
            semi_add(&p, key, tag);
        }
        *out = p;
        return true;
    }
    return false;
}

/* Adds a part per disjunct of the OR chain w; false if one is unusable. */
static bool semi_or(Scan *sc, const Expr *w, SemiParts *parts) {
    if (w->kind == EX_BINARY && w->op == OP_OR) return semi_or(sc, w->a, parts) && semi_or(sc, w->b, parts);
    int k = notnull_level(sc->sl, w);
    SemiPart p;
    if (k < 0 || !semi_part(sc, k, sc->items[k].on, &p)) return false;
    vec_push(parts, p);
    return true;
}

/* The first AND-term of w that gives a filter. */
static bool semi_terms(Scan *sc, const Expr *w, SemiParts *parts) {
    if (!w) return false;
    if (w->kind == EX_BINARY && w->op == OP_AND) return semi_terms(sc, w->a, parts) || semi_terms(sc, w->b, parts);
    parts->len = 0;
    return semi_or(sc, w, parts) && parts->len;
}

static int cmp_u32(const void *a, const void *b) {
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return (x > y) - (x < y);
}

/* semi_list for few keys on columns of ascending integers (ids, as
 * often): each key is a binary search in the column's copy. */
static bool semi_sorted(Scan *sc, const struct SemiFilter *f, ColView *v) {
    Table *t = sc->sl->src[0].t;
    size_t keys = 0;
    for (int i = 0; i < f->n; i++) {
        for (size_t j = 0; j <= f->parts[i].mask; j++) keys += f->parts[i].tag[j] != 0;
    }
    if (keys * 32 > t->rows.len) return false;
    for (int i = 0; i < f->n; i++) {
        if (!colcache_view_sorted(t, f->parts[i].col0, &v[i])) return false;
    }
    VEC(uint32_t) at = {0};
    for (int i = 0; i < f->n; i++) {
        const SemiPart *p = &f->parts[i];
        for (size_t j = 0; j <= p->mask; j++) {
            if (p->tag[j] != 1) continue; /* (a non-integral real equals no integer) */
            const int64_t key = (int64_t)p->keys[j];
            size_t lo = 0, hi = v[i].n;
            while (lo < hi) {
                size_t mid = lo + (hi - lo) / 2;
                if (v[i].iv[mid] < key) lo = mid + 1;
                else hi = mid;
            }
            for (; lo < v[i].n && v[i].iv[lo] == key; lo++) vec_push(&at, (uint32_t)lo);
        }
    }
    if (at.len) qsort(at.items, at.len, sizeof *at.items, cmp_u32); /* (level 0 walks them in row order) */
    uint32_t *ix = arena_alloc_raw(sc->ctx->arena, sizeof(uint32_t) * (at.len + 1));
    size_t m = 0;
    for (size_t k = 0; k < at.len; k++) {
        if (!m || ix[m - 1] != at.items[k]) ix[m++] = at.items[k];
    }
    vec_free(&at);
    sc->semi_ix = ix;
    sc->semi_n = m;
    sc->outer = NULL; /* (its terms are tested on fewer rows now) */
    return true;
}

/* filter_scan columns: when level 0 scans all rows and every part keys
 * on a column, the rows that pass are found in the columns' contiguous
 * copies (colcache.h) and level 0 walks only those (sc->semi_ix). */
static bool semi_list(Scan *sc, const struct SemiFilter *f) {
    Table *t = sc->sl->src[0].t;
    if (!colcache_on() || !access_level_scans(sc, 0) || f->n > 8) return false;
    for (int i = 0; i < f->n; i++) {
        if (f->parts[i].col0 < 0) return false;
    }
    ColView v[8];
    if (semi_sorted(sc, f, v)) return true;
    for (int i = 0; i < f->n; i++) {
        if (!colcache_view(t, f->parts[i].col0, &v[i])) return false;
    }
    size_t n = t->rows.len, m = 0;
    uint32_t *ix = arena_alloc_raw(sc->ctx->arena, sizeof(uint32_t) * (n + 1));
    /* the parts' integer keys as an 8192-bit filter (1 KB, in L1): most
     * rows fail it with one bit test, before any hash probe */
    uint64_t bloom[128] = {0};
    for (int i = 0; i < f->n; i++) {
        const SemiPart *p = &f->parts[i];
        for (size_t j = 0; j <= p->mask; j++) {
            if (p->tag[j] != 1) continue;
            uint64_t h = (p->keys[j] * 0x9E3779B97F4A7C15ull) >> 51;
            bloom[h >> 6] |= 1ull << (h & 63);
        }
    }
    for (size_t r = 0; r < n; r++) {
        for (int i = 0; i < f->n; i++) {
            uint8_t k = v[i].kind[r];
            if (k == 1) {
                uint64_t h = ((uint64_t)v[i].iv[r] * 0x9E3779B97F4A7C15ull) >> 51;
                if (!((bloom[h >> 6] >> (h & 63)) & 1)) continue;
            }
            if (k != 1 && k != 2) continue;
            Value x;
            if (k == 1) {
                x = v_int(v[i].iv[r]);
            } else {
                double d;
                memcpy(&d, &v[i].iv[r], sizeof d);
                x = v_real(d);
            }
            uint64_t key;
            uint8_t tag;
            if (semi_key(x, &key, &tag) && semi_has(&f->parts[i], key, tag)) {
                ix[m++] = (uint32_t)r;
                break;
            }
        }
    }
    sc->semi_ix = ix;
    sc->semi_n = m;
    sc->outer = NULL; /* (its terms are tested on fewer rows now) */
    return true;
}

void access_plan_semi(Scan *sc, const Expr *where) {
    const SourceList *sl = sc->sl;
    sc->semi = NULL;
    sc->semi_ix = NULL;
    sc->semi_n = 0;
    if (sc->ord || sc->rj) return; /* level 0 is not the first table; RIGHT / FULL: every row is wanted */
    if (sl->n < 2 || sl->src[0].t->rows.len < 256) return;
    if (!where) return;
    size_t others = 0;
    for (int k = 1; k < sl->n; k++) others += sl->src[k].t->rows.len;
    if (others * 4 > sl->src[0].t->rows.len) return; /* sets cost more than they save */
    SemiParts parts = {0};
    if (semi_terms(sc, where, &parts)) {
        struct SemiFilter *f = arena_alloc(sc->ctx->arena, sizeof *f);
        f->n = (int)parts.len;
        f->parts = arena_alloc(sc->ctx->arena, sizeof(SemiPart) * parts.len);
        memcpy(f->parts, parts.items, sizeof(SemiPart) * parts.len);
        sc->semi = f;
        bool listed = semi_list(sc, f);
        plan_note(sc->ctx->db, "SEMI-JOIN FILTER ON %s (rows of the other tables' join keys%s)", sl->src[0].name,
                  listed ? ", from column copies" : "");
    }
    vec_free(&parts);
}
bool access_semi_pass(const struct SemiFilter *f, const Row *r) {
    for (int i = 0; i < f->n; i++) {
        const SemiPart *p = &f->parts[i];
        Value v = p->col0 < 0 ? v_int(r->rowid) : r->vals[p->col0];
        uint64_t key;
        uint8_t tag;
        if (semi_key(v, &key, &tag) && semi_has(p, key, tag)) return true;
    }
    return false;
}
