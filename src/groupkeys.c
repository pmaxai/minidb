/* Group numbers (groupkeys.h): each key's values are numbered alone, from a
 * table with a place for every integer of their range where that is small,
 * else from a hash table; several keys then by the pairs of their numbers. */
#include "groupkeys.h"

#include <stdlib.h>
#include <string.h>

#include "ast.h"
#include "computed.h"
#include "util.h"

enum { SAMPLE = 1024, AHEAD = 12 };

void group_numbers_free(GroupNumbers *g) {
    free(g->of);
    free(g->first);
    *g = (GroupNumbers){0};
}

static void numbers_init(GroupNumbers *g, size_t m) {
    *g = (GroupNumbers){.of = xmalloc(sizeof *g->of * (m + 1)), .first = xmalloc(sizeof *g->first * (m + 1))};
}

static inline uint64_t int_hash(uint64_t x) {
    x = (x ^ x >> 32) * 0x9E3779B97F4A7C15ull; /* (reals: the bits that differ may be anywhere) */
    x = (x ^ x >> 29) * 0xbf58476d1ce4e5b9ull;
    return x ^ x >> 32;
}

/* The i-th of some places spread over 0 … m - 1 without a period. */
static inline size_t spread(size_t i, size_t m) { return (size_t)((double)(i * 0x9E3779B97F4A7C15ull >> 11) * 0x1p-53 * (double)m); }

/* Places for a hash table of m rows whose values have the hashes hash(ud,
 * row): enough for all of them if a sample shows hardly any twice. */
static size_t places(uint64_t (*hash)(const void *ud, size_t x), const void *ud, size_t m) {
    size_t cap = 1024;
    if (m < SAMPLE * 4) return cap;
    uint64_t seen[SAMPLE * 4] = {0};
    size_t some = 0;
    for (size_t i = 0; i < SAMPLE; i++) {
        const uint64_t h = hash(ud, spread(i, m)) | 1;
        size_t j = (size_t)(h >> 40) % (SAMPLE * 4);
        while (seen[j] && seen[j] != h) j = (j + 1) % (SAMPLE * 4);
        some += !seen[j];
        seen[j] = h;
    }
    const size_t want = some > SAMPLE - SAMPLE / 16 ? m * 2 : some * 8;
    while (cap < want) cap *= 2;
    return cap;
}

typedef struct Ints {
    const int64_t *key;
    const uint8_t *kind; /* 0: NULL (NULL: there are none) */
} Ints;

static uint64_t hash_of_int(const void *ud, size_t x) {
    const Ints *in = ud;
    return in->kind && !in->kind[x] ? 0 : int_hash((uint64_t)in->key[x]); /* (a NULL's second half is never written) */
}

typedef struct IntSlot {
    int64_t key;
    uint32_t group; /* + 1; 0: empty */
} IntSlot;

static IntSlot *ints_grown(IntSlot *was, size_t cap, size_t to) {
    IntSlot *s = xcalloc(to, sizeof *s);
    for (size_t i = 0; i < cap; i++) {
        if (!was[i].group) continue;
        size_t j = (size_t)int_hash((uint64_t)was[i].key) & (to - 1);
        while (s[j].group) j = (j + 1) & (to - 1);
        s[j] = was[i];
    }
    free(was);
    return s;
}

static inline uint32_t one_more(GroupNumbers *g, size_t x) {
    g->first[g->n] = (uint32_t)x;
    return (uint32_t)++g->n;
}

static void number_ints(const Ints *in, size_t m, GroupNumbers *g) {
    const int64_t *key = in->key;
    int64_t lo = INT64_MAX, hi = INT64_MIN;
    if (!in->kind) {
        for (size_t x = 0; x < m; x++) lo = key[x] < lo ? key[x] : lo, hi = key[x] > hi ? key[x] : hi;
    } else {
        for (size_t x = 0; x < m; x++) {
            if (in->kind[x]) lo = key[x] < lo ? key[x] : lo, hi = key[x] > hi ? key[x] : hi;
        }
    }
    uint32_t null = 0;
    const uint64_t range = hi < lo ? 0 : (uint64_t)hi - (uint64_t)lo;
    if (range < m * 4 + 256) {
        uint32_t *at = xcalloc((size_t)range + 1, sizeof *at);
        for (size_t x = 0; x < m; x++) {
            uint32_t *s = in->kind && !in->kind[x] ? &null : &at[(uint64_t)key[x] - (uint64_t)lo];
            if (!*s) *s = one_more(g, x);
            g->of[x] = *s - 1;
        }
        free(at);
        return;
    }
    size_t cap = places(hash_of_int, in, m), used = 0;
    IntSlot *s = xcalloc(cap, sizeof *s);
    for (size_t x = 0; x < m; x++) {
        if (x + AHEAD < m) __builtin_prefetch(&s[(size_t)int_hash((uint64_t)key[x + AHEAD]) & (cap - 1)]);
        if (in->kind && !in->kind[x]) {
            if (!null) null = one_more(g, x);
            g->of[x] = null - 1;
            continue;
        }
        size_t j = (size_t)int_hash((uint64_t)key[x]) & (cap - 1);
        while (s[j].group && s[j].key != key[x]) j = (j + 1) & (cap - 1);
        if (!s[j].group) {
            s[j] = (IntSlot){key[x], one_more(g, x)};
            g->of[x] = s[j].group - 1;
            if (++used * 2 > cap) s = ints_grown(s, cap, cap * 4), cap *= 4;
            continue;
        }
        g->of[x] = s[j].group - 1;
    }
    free(s);
}

/* A text's hash (8 bytes at a time, multiply-xorshift). */
static inline uint64_t text_hash(const char *s, uint32_t n) {
    uint64_t h = 0x9E3779B97F4A7C15ull ^ n;
    uint32_t i = 0;
    for (; i + 8 <= n; i += 8) {
        uint64_t w;
        memcpy(&w, s + i, 8);
        h = (h ^ w) * 0xbf58476d1ce4e5b9ull;
        h ^= h >> 31;
    }
    if (i < n) {
        uint64_t w = 0;
        memcpy(&w, s + i, n - i);
        h = (h ^ w) * 0x94d049bb133111ebull;
        h ^= h >> 29;
    }
    return h;
}

typedef struct Texts {
    Row *const *rows;
    const uint32_t *ix;
    size_t lo;
    int col;
} Texts;

static inline const Value *text_at(const Texts *t, size_t x) { return &t->rows[t->ix ? t->ix[t->lo + x] : t->lo + x]->vals[t->col]; }

static uint64_t hash_of_text(const void *ud, size_t x) {
    const Value *v = text_at(ud, x);
    return v->type == VT_TEXT ? text_hash(v->u.s, v->n) : 0;
}

typedef struct TextSlot {
    uint64_t hash;
    uint32_t group; /* + 1; 0: empty */
} TextSlot;

static TextSlot *texts_grown(TextSlot *was, size_t cap, size_t to) {
    TextSlot *s = xcalloc(to, sizeof *s);
    for (size_t i = 0; i < cap; i++) {
        if (!was[i].group) continue;
        size_t j = (size_t)was[i].hash & (to - 1);
        while (s[j].group) j = (j + 1) & (to - 1);
        s[j] = was[i];
    }
    free(was);
    return s;
}

static void number_texts(const Texts *t, size_t m, GroupNumbers *g) {
    enum { SOME = 256 };
    size_t cap = places(hash_of_text, t, m), used = 0;
    TextSlot *s = xcalloc(cap, sizeof *s);
    const Value *vals[SOME];
    uint64_t hash[SOME];
    uint32_t null = 0;
    for (size_t lo = 0; lo < m; lo += SOME) { /* (a few rows' hashes first: their places are fetched meanwhile) */
        const size_t n = m - lo < SOME ? m - lo : SOME;
        for (size_t i = 0; i < n; i++) {
            if (lo + i + AHEAD < m) __builtin_prefetch(text_at(t, lo + i + AHEAD));
            vals[i] = text_at(t, lo + i);
            if (vals[i]->type != VT_TEXT) continue;
            hash[i] = text_hash(vals[i]->u.s, vals[i]->n);
            __builtin_prefetch(&s[(size_t)hash[i] & (cap - 1)]);
        }
        for (size_t i = 0; i < n; i++) {
            const Value *v = vals[i];
            const size_t x = lo + i;
            if (v->type != VT_TEXT) {
                if (!null) null = one_more(g, x);
                g->of[x] = null - 1;
                continue;
            }
            size_t j = (size_t)hash[i] & (cap - 1);
            for (; s[j].group; j = (j + 1) & (cap - 1)) {
                if (s[j].hash != hash[i]) continue;
                const Value *k = text_at(t, g->first[s[j].group - 1]);
                if (k->n == v->n && (!v->n || memcmp(k->u.s, v->u.s, v->n) == 0)) break;
            }
            if (!s[j].group) {
                s[j] = (TextSlot){hash[i], one_more(g, x)};
                g->of[x] = s[j].group - 1;
                if (++used * 2 > cap) s = texts_grown(s, cap, cap * 4), cap *= 4;
                continue;
            }
            g->of[x] = s[j].group - 1;
        }
    }
    free(s);
}

GroupKey group_key_of(Table *t, const ColView *v, int col) {
    GroupKey k = {.v = *v, .col = col, .c = 1};
    k.short_texts = col >= 0 && colcache_short_texts(t, col);
    k.i2 = col >= 0 && !k.short_texts ? colcache_told_texts(t, col) : NULL;
    return k;
}

int64_t group_key_int(const GroupKey *k, int64_t v) {
    return k->op == OP_MOD ? mod_by_recip(v, k->c, 1.0 / (double)k->c) : k->op == OP_DIV ? v / k->c : v;
}

/* One key's numbers. */
static bool number_key(const Table *t, const GroupKey *k, const uint32_t *ix, size_t lo, size_t m, GroupNumbers *g) {
    size_t count[5];
    colcache_kinds(&k->v, ix, lo, m, count);
    const size_t some = m - count[0];
    const int class = count[1] == some ? 1 : count[2] == some ? 2 : count[4] == some ? 4 : 3;
    if (class == 3 || (class != 1 && k->op) || (class == 4 && k->col < 0)) return false;
    if (class == 4 && !k->short_texts && !k->i2 && k->col >= COMPUTED) return false; /* (another statement put that copy out: what its keys tell is not known) */
    if (class == 4 && !k->short_texts && k->i2) { /* (the first halves, then the second) */
        GroupKey half = *k;
        half.short_texts = true;
        GroupNumbers rest;
        if (!number_key(t, &half, ix, lo, m, g)) return false;
        half.v.iv = k->i2;
        number_key(t, &half, ix, lo, m, &rest);
        group_numbers_divide(g, &rest, m);
        return true;
    }
    numbers_init(g, m);
    if (class == 4 && !k->short_texts) {
        number_texts(&(Texts){t->rows.items, ix, lo, k->col}, m, g);
        return true;
    }
    Ints in = {k->v.iv + lo, some < m ? k->v.kind + lo : NULL};
    int64_t *key = NULL;
    uint8_t *kind = NULL;
    if (ix || k->op || class == 2) {
        key = xmalloc(sizeof *key * (m + 1));
        const double rc = 1.0 / (double)k->c;
        for (size_t x = 0; x < m; x++) key[x] = k->v.iv[ix ? ix[lo + x] : lo + x];
        for (size_t x = 0; x < m && k->op == OP_MOD; x++) key[x] = mod_by_recip(key[x], k->c, rc);
        for (size_t x = 0; x < m && k->op == OP_DIV; x++) key[x] /= k->c;
        for (size_t x = 0; x < m && class == 2; x++) key[x] = key[x] == INT64_MIN ? 0 : key[x]; /* (-0.0 is 0.0) */
        in.key = key;
    }
    if (ix && in.kind) {
        kind = xmalloc(m + 1);
        for (size_t x = 0; x < m; x++) kind[x] = k->v.kind[ix[lo + x]];
        in.kind = kind;
    }
    number_ints(&in, m, g);
    free(key);
    free(kind);
    return true;
}

void group_numbers_divide(GroupNumbers *a, GroupNumbers *b, size_t m) {
    if (b->n > 1 && a->n > 1) {
        int64_t *key = xmalloc(sizeof *key * (m + 1));
        for (size_t x = 0; x < m; x++) key[x] = (int64_t)((uint64_t)a->of[x] * b->n + b->of[x]);
        group_numbers_free(a);
        numbers_init(a, m);
        number_ints(&(Ints){key, NULL}, m, a);
        free(key);
    } else if (b->n > 1) {
        const GroupNumbers x = *a;
        *a = *b;
        *b = x;
    }
    group_numbers_free(b);
}

bool group_numbers(const Table *t, const GroupKey *k, int nk, const uint32_t *ix, size_t lo, size_t m, GroupNumbers *out) {
    if (m >= UINT32_MAX || !number_key(t, &k[0], ix, lo, m, out)) return false;
    for (int i = 1; i < nk; i++) {
        GroupNumbers next;
        if (!number_key(t, &k[i], ix, lo, m, &next)) {
            group_numbers_free(out);
            return false;
        }
        group_numbers_divide(out, &next, m);
    }
    return true;
}
