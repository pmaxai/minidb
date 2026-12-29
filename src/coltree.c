/* Conditions of several terms over the column copies: see coltree.h. */
#include "textset.h"
#include "coltree_int.h"
#include "eval.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#if defined(__x86_64__)
#include <immintrin.h>
#define AVX2 __attribute__((target("avx2")))
#ifdef __clang__
#define AVX512 __attribute__((target("avx512f,avx512bw,avx512vl,avx512dq")))
#else
#define AVX512 __attribute__((target("avx512f,avx512bw,avx512vl,avx512dq,prefer-vector-width=512")))
#endif
#define HAVE_X86 1
#endif
#define INLINE static inline __attribute__((always_inline))

/* ---- one row ---- */

enum { ROW_NULL = 2 }; /* (beside 1, 0 and -1, undecided) */

static Value number_at(uint8_t kind, int64_t iv) {
    if (kind == 1) return v_int(iv);
    double d;
    memcpy(&d, &iv, sizeof d);
    return v_real(d);
}

static int term_at(const TreeNode *n, const ColCache *c, size_t i) {
    const NumTerm *t = &n->t;
    const uint8_t k = c->kind[i];
    if (t->k.type == VT_NULL) return k == CC_UNKNOWN ? -1 : (k == 0) == (t->op == OP_EQ);
    if (k == 0) return ROW_NULL;
    if (n->mod) return k == 1 ? op_holds(t->op, value_compare(v_int(c->iv[i] % n->mod), t->k)) : -1;
    if (t->k.type == VT_TEXT) {
        if (k != 4) return -1;
        if (t->op == OP_EQ || t->op == OP_NE) {
            const int same = text_equals(c, i, &t->key);
            return same < 0 ? -1 : same == (t->op == OP_EQ);
        }
        const int side = text_against(c, i, &t->key);
        return side == 2 ? -1 : op_holds(t->op, side);
    }
    return k >= 3 ? -1 : op_holds(t->op, value_compare(number_at(k, c->iv[i]), t->k));
}

static bool has_int(const TreeList *l, int64_t x) {
    if (!l->nint || x < l->ints[0] || x > l->ints[l->nint - 1]) return false;
    if (l->bits) {
        const uint64_t at = (uint64_t)x - (uint64_t)l->ints[0];
        return l->bits[at / 64] >> (at % 64) & 1;
    }
    int lo = 0, hi = l->nint;
    while (hi - lo > 1) {
        const int mid = (lo + hi) / 2;
        if (l->ints[mid] <= x) lo = mid;
        else hi = mid;
    }
    return l->ints[lo] == x;
}

static int list_at(const TreeNode *n, const ColCache *c, size_t i) {
    const TreeList *l = &n->list;
    const uint8_t k = c->kind[i];
    if (l->none) return 0;
    if (k == 0) return ROW_NULL;
    if (k == 3 || k == CC_UNKNOWN) return -1;
    if (k == 4 && l->held) {
        const int in = textset_at(l->held, c, i);
        if (in) return in;
    } else if (k == 4) {
        const TextKey x = {.a = (uint64_t)c->iv[i], .b = c->i2 ? (uint64_t)c->i2[i] : 0, .h = c->i2 ? c->th[i] : 0};
        int lo = 0, hi = l->ntext;
        if (l->hash_bits) {
            const uint64_t at = key_hash_bits(x.a, x.b, l->hash_bits);
            if (!(l->hashed[c->i2 != NULL][at / 64] >> (at % 64) & 1)) return l->null ? ROW_NULL : 0;
        }
        while (lo < hi) {
            const int mid = (lo + hi) / 2;
            if (by_key(&l->texts[mid], &x) < 0) lo = mid + 1;
            else hi = mid;
        }
        const int same = lo < l->ntext ? text_equals(c, i, &l->texts[lo]) : 0;
        if (same) return same;
    } else {
        const Value v = number_at(k, c->iv[i]);
        int64_t x;
        if (whole_number(v, &x)) {
            if (has_int(l, x)) return 1;
        } else {
            for (int j = 0; j < l->nreal && l->reals[j] <= v.u.r; j++) {
                if (l->reals[j] == v.u.r) return 1;
            }
        }
    }
    return l->null ? ROW_NULL : 0;
}

static int node_at(const TreeNode *n, ColCache *const *cs, size_t i) {
    if (n->kind == TN_TERM) return term_at(n, cs[n->slot], i);
    if (n->kind == TN_LIST) return list_at(n, cs[n->slot], i);
    const int a = node_at(n->a, cs, i);
    if (n->kind == TN_NOT) return a == 0 || a == 1 ? !a : a;
    const int ends = n->kind == TN_OR; /* (what either side alone decides) */
    if (a == ends) return ends;
    const int b = node_at(n->b, cs, i);
    if (b == ends) return ends;
    return a == -1 || b == -1 ? -1 : a == ROW_NULL || b == ROW_NULL ? ROW_NULL : !ends;
}

int coltree_at(const ColTree *x, ColCache *const *cs, size_t i, bool nulls) {
    const int r = node_at(x->root, cs, i);
    return r == ROW_NULL ? (nulls ? -1 : 0) : r;
}

/* ---- a block of rows ---- */

#define EACH(type, op)                                                             \
    {                                                                             \
        const type *restrict p = v;                                               \
        for (size_t i = 0; i < n; i++) m->t[i] = p[i] op k;                       \
        for (size_t i = 0; i < n; i++) m->f[i] = m->t[i] ^ 1;                     \
        break;                                                                    \
    }
#define EACH_OP(type)                                                             \
    switch (op) {                                                                 \
    case OP_EQ: EACH(type, ==)                                                    \
    case OP_NE: EACH(type, !=)                                                    \
    case OP_LT: EACH(type, <)                                                     \
    case OP_LE: EACH(type, <=)                                                    \
    case OP_GT: EACH(type, >)                                                     \
    default: EACH(type, >=)                                                       \
    }

/* n integers, or reals, against k: all of them have a value. */
INLINE void ints_against(const int64_t *v, size_t n, OpKind op, int64_t k, Masks *restrict m) { EACH_OP(int64_t) }
INLINE void shorts_against(const int16_t *v, size_t n, OpKind op, int16_t k, Masks *restrict m) { EACH_OP(int16_t) }
INLINE void bytes_against(const int8_t *v, size_t n, OpKind op, int8_t k, Masks *restrict m) { EACH_OP(int8_t) }
#undef EACH
#define EACH(type, op)                                                             \
    {                                                                             \
        for (size_t i = 0; i < n; i++) {                                          \
            type x;                                                               \
            memcpy(&x, v + i, sizeof x);                                          \
            m->t[i] = x op k;                                                     \
        }                                                                         \
        for (size_t i = 0; i < n; i++) m->f[i] = m->t[i] ^ 1;                     \
        break;                                                                    \
    }
INLINE void reals_against(const int64_t *v, size_t n, OpKind op, double k, Masks *restrict m) { EACH_OP(double) }

/* Only rows of this kind count; NULLs are neither, others undecided. */
INLINE void only_kind(const uint8_t *restrict kind, size_t n, uint8_t want, Masks *restrict m) {
    for (size_t i = 0; i < n; i++) {
        const uint8_t is = kind[i] == want;
        m->t[i] &= is;
        m->f[i] &= is;
        m->u[i] = (uint8_t)((kind[i] != 0) & (is ^ 1));
    }
}

INLINE void texts_against(const uint8_t *restrict kind, const uint64_t *restrict v, const uint64_t *restrict w, const uint32_t *restrict h, size_t n, const NumTerm *t, bool exact, Masks *restrict m) {
    const uint8_t less = op_holds(t->op, -1), more = op_holds(t->op, 1), same = exact && op_holds(t->op, 0), open = !exact;
    const uint64_t a = t->key.a, b = t->key.b;
    for (size_t i = 0; i < n; i++) {
        const uint64_t x = w ? w[i] : b;
        const uint8_t text = kind[i] == 4, eq = (v[i] == a) & (x == b) & (!h || h[i] == t->key.h), lt = (v[i] < a) | ((v[i] == a) & (x < b)), gt = (lt | eq) ^ 1;
        const uint8_t yes = (uint8_t)((lt & less) | (gt & more) | (eq & same)), left = eq & open;
        m->t[i] = text & yes;
        m->u[i] = (uint8_t)((text & left) | ((kind[i] != 0) & (text ^ 1)));
        m->f[i] = (uint8_t)(text & (yes ^ 1) & (left ^ 1));
    }
}

/* k as a number that columns of integers (of reals) are compared with
 * exactly. */
static bool as_int(Value k, int64_t *x) { return k.type == VT_INT && (*x = k.u.i, true); }
static bool as_real(Value k, double *x) {
    if (k.type == VT_REAL) return *x = k.u.r, true;
    return k.type == VT_INT && k.u.i <= 1ll << 53 && k.u.i >= -(1ll << 53) && (*x = (double)k.u.i, true);
}

/* Row by row, those whose kind is `kind` (0: all). */
static void rows_one_by_one(const TreeNode *n, const ColCache *c, size_t lo, size_t rows, uint8_t kind, Masks *m) {
    for (size_t i = 0; i < rows; i++) {
        if (kind && c->kind[lo + i] != kind) continue;
        const int r = n->kind == TN_TERM ? term_at(n, c, lo + i) : list_at(n, c, lo + i);
        m->t[i] = r == 1;
        m->f[i] = r == 0;
        m->u[i] = r == -1;
    }
}

INLINE void remainders(const int64_t *restrict v, size_t n, int64_t by, int64_t *restrict out) {
    if (by < 1 << 30) {
        /* (the quotient as a double: exact enough for 32 bits, and quicker than dividing) */
        const double one = 1.0 / (double)by;
        bool small = true;
        for (size_t i = 0; i < n; i++) small &= v[i] > -(1 << 30) && v[i] < 1 << 30;
        if (small) {
            for (size_t i = 0; i < n; i++) {
                const int32_t x = (int32_t)v[i], b = (int32_t)by;
                int32_t r = x - (int32_t)((double)x * one) * b; /* (off by one quotient at most) */
                r += r <= -b ? b : 0;
                r -= r >= b ? b : 0;
                r += x >= 0 && r < 0 ? b : 0;
                r -= x < 0 && r > 0 ? b : 0;
                out[i] = r;
            }
            return;
        }
    }
    for (size_t i = 0; i < n; i++) out[i] = v[i] % by;
}

INLINE void term_block(const TreeNode *n, const ColCache *c, size_t lo, size_t rows, Masks *m) {
    const NumTerm *t = &n->t;
    const size_t b = lo / CC_B;
    const uint8_t *kind = c->kind + lo;
    const int64_t *iv = c->iv + lo;
    const bool ints = c->bnonint[b] == 0;
    int64_t k = 0;
    double r = 0;
    if (t->k.type == VT_NULL) {
        const uint8_t is = t->op == OP_EQ;
        for (size_t i = 0; i < rows; i++) {
            const uint8_t open = kind[i] == CC_UNKNOWN;
            m->t[i] = (uint8_t)(((kind[i] == 0) ^ is ^ 1) & (open ^ 1));
            m->f[i] = (uint8_t)((m->t[i] | open) ^ 1);
            m->u[i] = open;
        }
    } else if (t->k.type == VT_TEXT) {
        const uint64_t *second = c->i2 ? (const uint64_t *)c->i2 + lo : NULL;
        if (second && (t->op == OP_EQ || t->op == OP_NE)) texts_against(kind, (const uint64_t *)iv, second, c->th + lo, rows, t, t->key.whole, m);
        else texts_against(kind, (const uint64_t *)iv, second, NULL, rows, t, texts_exact(c, &t->key), m);
    } else if (n->mod && as_int(t->k, &k)) {
        int64_t rest[CC_B];
        remainders(iv, rows, n->mod, rest);
        ints_against(rest, rows, t->op, k, m);
        only_kind(kind, rows, 1, m);
    } else if (!n->mod && ints && as_int(t->k, &k)) {
        memset(m->u, 0, rows);
        if (c->bsmall[b] && k >= INT8_MIN && k <= INT8_MAX) bytes_against(c->i8 + lo, rows, t->op, (int8_t)k, m);
        else if (c->bmed[b] && k >= INT16_MIN && k <= INT16_MAX) shorts_against(c->i16 + lo, rows, t->op, (int16_t)k, m);
        else ints_against(iv, rows, t->op, k, m);
    } else if (!n->mod && kind[0] == 2 && as_real(t->k, &r)) {
        reals_against(iv, rows, t->op, r, m);
        only_kind(kind, rows, 2, m);
        if (memchr(kind, 1, rows)) rows_one_by_one(n, c, lo, rows, 1, m);
    } else if (!n->mod && as_int(t->k, &k)) {
        ints_against(iv, rows, t->op, k, m);
        only_kind(kind, rows, 1, m);
        if (memchr(kind, 2, rows)) rows_one_by_one(n, c, lo, rows, 2, m);
    } else {
        rows_one_by_one(n, c, lo, rows, 0, m);
    }
}

/* Which of n integers (kind 1; all: they are all of it) the list has. */
INLINE void ints_listed(const TreeList *l, const uint8_t *restrict kind, const int64_t *restrict iv, const int16_t *restrict shorts, bool all, size_t n, uint8_t *restrict yes) {
    memset(yes, 0, n);
    if (l->bits) {
        const uint64_t least = (uint64_t)l->ints[0], span = (uint64_t)l->ints[l->nint - 1] - least;
        for (size_t i = 0; i < n; i++) {
            const uint64_t at = (uint64_t)iv[i] - least;
            yes[i] = at <= span && (l->bits[at / 64] >> (at % 64) & 1);
        }
    } else if (l->nint <= LIST_FEW) {
        for (int j = 0; j < l->nint; j++) {
            const int64_t x = l->ints[j];
            if (shorts && x >= INT16_MIN && x <= INT16_MAX) {
                const int16_t k = (int16_t)x;
                for (size_t i = 0; i < n; i++) yes[i] |= shorts[i] == k;
            } else if (!shorts) {
                for (size_t i = 0; i < n; i++) yes[i] |= iv[i] == x;
            }
        }
    } else {
        for (size_t i = 0; i < n; i++) yes[i] = has_int(l, iv[i]);
    }
    for (size_t i = 0; i < n && !all; i++) yes[i] &= kind[i] == 1;
}

INLINE void reals_listed(const double *k, int nk, const uint8_t *restrict kind, const int64_t *restrict iv, size_t n, uint8_t *restrict yes) {
    memset(yes, 0, n);
    for (int j = 0; j < nk; j++) {
        const double x = k[j];
        for (size_t i = 0; i < n; i++) {
            double v;
            memcpy(&v, iv + i, sizeof v);
            yes[i] |= v == x;
        }
    }
    for (size_t i = 0; i < n; i++) yes[i] &= kind[i] == 2;
}

/* Which texts the list has: in t those it has, in u those to be looked at. */
INLINE void texts_listed(const TreeList *l, const ColCache *c, size_t lo, size_t n, Masks *m) {
    const uint64_t *restrict v = (const uint64_t *)c->iv + lo, *restrict w = c->i2 ? (const uint64_t *)c->i2 + lo : NULL;
    const uint32_t *restrict h = c->i2 ? c->th + lo : NULL;
    memset(m->t, 0, n);
    memset(m->u, 0, n);
    for (int j = 0; j < l->ntext; j++) {
        const uint64_t a = l->texts[j].a, b = l->texts[j].b;
        const uint32_t also = l->texts[j].h;
        uint8_t *restrict to = (w ? l->texts[j].whole : texts_exact(c, &l->texts[j])) ? m->t : m->u;
        if (w) {
            for (size_t i = 0; i < n; i++) to[i] |= (v[i] == a) & (w[i] == b) & (h[i] == also);
        } else {
            for (size_t i = 0; i < n; i++) to[i] |= v[i] == a;
        }
    }
    const uint8_t *restrict kind = c->kind + lo;
    for (size_t i = 0; i < n; i++) m->t[i] &= kind[i] == 4;
    for (size_t i = 0; i < n; i++) m->u[i] &= kind[i] == 4;
}

INLINE void list_block(const TreeNode *n, const ColCache *c, size_t lo, size_t rows, Masks *m) {
    const TreeList *l = &n->list;
    const uint8_t *restrict kind = c->kind + lo;
    const int64_t *restrict iv = c->iv + lo;
    const size_t b = lo / CC_B;
    const uint8_t rest = !l->null; /* (one that is none of them: false, or NULL) */
    double reals[LIST_FEW];
    int nreal = 0;
    size_t first = 0;
    while (first < rows && kind[first] == 0) first++;
    uint8_t main = first < rows ? kind[first] : 1; /* the kind of most values: all rows at once, others one by one */
    if (main == 2 && !l->set && l->nint + l->nreal <= LIST_FEW) {
        for (int j = 0; j < l->nreal; j++) reals[nreal++] = l->reals[j];
        for (int j = 0; j < l->nint && main; j++) main = as_real(v_int(l->ints[j]), &reals[nreal++]) ? 2 : 0;
    } else if (main == 2 || (main == 4 && l->ntext > LIST_FEW) || main == 3 || main == CC_UNKNOWN) {
        main = 0;
    }
    if (l->none || !main) {
        rows_one_by_one(n, c, lo, rows, 0, m);
        return;
    }
    if (main == 4 && l->held) {
        textset_block(l->held, c, lo, rows, m->t, m->u);
    } else if (main == 4) {
        texts_listed(l, c, lo, rows, m);
    } else {
        memset(m->u, 0, rows);
        if (main == 1) ints_listed(l, kind, iv, c->bmed[b] ? c->i16 + lo : NULL, c->bnonint[b] == 0, rows, m->t);
        else reals_listed(reals, nreal, kind, iv, rows, m->t);
    }
    if (main == 1 && c->bnonint[b] == 0) {
        for (size_t i = 0; i < rows; i++) m->f[i] = (m->t[i] ^ 1) & rest;
        return;
    }
    uint8_t others = 0;
    for (size_t i = 0; i < rows; i++) m->f[i] = (uint8_t)((m->t[i] ^ 1) & (m->u[i] ^ 1) & (kind[i] == main) & rest);
    for (size_t i = 0; i < rows; i++) others |= (kind[i] != 0) & (kind[i] != main);
    for (uint8_t k = 1; others && k <= CC_UNKNOWN; k++) {
        if (k != main) rows_one_by_one(n, c, lo, rows, k, m);
    }
}

_Static_assert(sizeof((ColTest *)0)->of / sizeof(struct ColCache *) == TREE_COLS, "ColTest.of holds a tree's columns");

typedef void (*LeafFn)(const TreeNode *n, const ColCache *c, size_t lo, size_t rows, Masks *m);
static void leaf_plain(const TreeNode *n, const ColCache *c, size_t lo, size_t rows, Masks *m) {
    if (n->kind == TN_TERM) term_block(n, c, lo, rows, m);
    else list_block(n, c, lo, rows, m);
}
#ifdef HAVE_X86
AVX2 static void leaf_avx2(const TreeNode *n, const ColCache *c, size_t lo, size_t rows, Masks *m) {
    if (n->kind == TN_TERM) term_block(n, c, lo, rows, m);
    else list_block(n, c, lo, rows, m);
}
AVX512 static void leaf_avx512(const TreeNode *n, const ColCache *c, size_t lo, size_t rows, Masks *m) {
    if (n->kind == TN_TERM) term_block(n, c, lo, rows, m);
    else list_block(n, c, lo, rows, m);
}
static bool has_avx512(void) { return __builtin_cpu_supports("avx512f") && __builtin_cpu_supports("avx512bw") && __builtin_cpu_supports("avx512vl") && __builtin_cpu_supports("avx512dq"); }
static LeafFn leaf_fn(void) {
    if (has_avx512()) return leaf_avx512;
    return __builtin_cpu_supports("avx2") ? leaf_avx2 : leaf_plain;
}
#else
static LeafFn leaf_fn(void) { return leaf_plain; }
#endif

void masks_and(Masks *restrict m, const Masks *restrict o, size_t rows) {
    for (size_t i = 0; i < rows; i++) m->t[i] &= o->t[i];
    for (size_t i = 0; i < rows; i++) m->f[i] |= o->f[i];
    for (size_t i = 0; i < rows; i++) m->u[i] = (uint8_t)((m->u[i] | o->u[i]) & (m->f[i] ^ 1));
}

static void node_block(const TreeNode *n, ColCache *const *cs, size_t lo, size_t rows, LeafFn fn, Masks *restrict m) {
    if (n->kind == TN_TERM || n->kind == TN_LIST) {
        fn(n, cs[n->slot], lo, rows, m);
        return;
    }
    node_block(n->a, cs, lo, rows, fn, m);
    if (n->kind == TN_NOT) {
        for (size_t i = 0; i < rows; i++) {
            const uint8_t t = m->t[i];
            m->t[i] = m->f[i];
            m->f[i] = t;
        }
        return;
    }
    Masks other;
    node_block(n->b, cs, lo, rows, fn, &other);
    const Masks *restrict o = &other;
    if (n->kind == TN_AND) {
        masks_and(m, o, rows);
    } else {
        for (size_t i = 0; i < rows; i++) m->t[i] |= o->t[i];
        for (size_t i = 0; i < rows; i++) m->f[i] &= o->f[i];
        for (size_t i = 0; i < rows; i++) m->u[i] = (uint8_t)((m->u[i] | o->u[i]) & (m->t[i] ^ 1));
    }
}

/* The rows lo … that are true or undecided. */
typedef size_t (*PickFn)(const Masks *m, size_t lo, size_t rows, uint32_t *out);
INLINE size_t pick_from(const Masks *m, size_t from, size_t lo, size_t rows, uint32_t *out) {
    size_t o = 0;
    for (size_t at = from; at < rows; at += 8) {
        uint64_t t = 0, u = 0;
        const size_t n = rows - at < 8 ? rows - at : 8;
        memcpy(&t, m->t + at, n);
        memcpy(&u, m->u + at, n);
        if (!(t | u)) continue;
        for (size_t i = at; i < at + n; i++) {
            out[o] = (uint32_t)(lo + i) | (m->u[i] ? CC_UNDECIDED : 0);
            o += m->t[i] | m->u[i];
        }
    }
    return o;
}
static size_t pick_plain(const Masks *m, size_t lo, size_t rows, uint32_t *out) { return pick_from(m, 0, lo, rows, out); }
#ifdef HAVE_X86
AVX512 static size_t pick_avx512(const Masks *m, size_t lo, size_t rows, uint32_t *out) {
    const __m512i step = _mm512_set1_epi32(16), flag = _mm512_set1_epi32((int)CC_UNDECIDED);
    __m512i at = _mm512_add_epi32(_mm512_set1_epi32((int)lo), _mm512_setr_epi32(0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15));
    size_t o = 0, i = 0;
    for (; i + 16 <= rows; i += 16, at = _mm512_add_epi32(at, step)) {
        const __m128i t = _mm_loadu_si128((const __m128i *)(m->t + i)), u = _mm_loadu_si128((const __m128i *)(m->u + i));
        const __mmask16 open = _mm_test_epi8_mask(u, u), any = open | _mm_test_epi8_mask(t, t);
        if (!any) continue;
        _mm512_storeu_si512(out + o, _mm512_maskz_compress_epi32(any, _mm512_mask_or_epi32(at, open, at, flag)));
        o += (size_t)__builtin_popcount(any);
    }
    return o + pick_from(m, i, lo, rows, out + o);
}
static PickFn pick_fn(void) { return has_avx512() ? pick_avx512 : pick_plain; }
#else
static PickFn pick_fn(void) { return pick_plain; }
#endif

void colterm_masks(const NumTerm *t, ColCache *const *cs, size_t lo, size_t rows, Masks *m) {
    if (t->tree) {
        node_block(t->tree->root, cs, lo, rows, leaf_fn(), m);
        return;
    }
    const TreeNode one = {.kind = TN_TERM, .t = *t};
    leaf_fn()(&one, cs[0], lo, rows, m);
}

size_t masks_left(const Masks *m, size_t rows, bool nulls) {
    size_t n = 0;
    for (size_t at = 0; at < rows; at += 128) { /* (sums that fit in a byte) */
        const size_t to = rows - at < 128 ? rows : at + 128;
        uint8_t some = 0;
        for (size_t i = at; i < to; i++) some = (uint8_t)(some + (nulls ? m->f[i] ^ 1 : m->t[i] | m->u[i]));
        n += some;
    }
    return n;
}

size_t masks_pick(Masks *m, size_t lo, size_t rows, bool nulls, uint32_t *out) {
    if (nulls) { /* (neither true nor false: to be looked at) */
        for (size_t i = 0; i < rows; i++) m->u[i] = (uint8_t)((m->t[i] | m->f[i]) ^ 1);
    }
    return pick_fn()(m, lo, rows, out);
}

bool coltree_masks(const ColTree *x, ColCache *const *cs, size_t lo, size_t rows, uint8_t *yes, uint8_t *no, uint8_t *open) {
    Masks m;
    node_block(x->root, cs, lo, rows, leaf_fn(), &m);
    memcpy(yes, m.t, rows);
    memcpy(no, m.f, rows);
    memcpy(open, m.u, rows);
    uint8_t any = 0;
    for (size_t i = 0; i < rows; i++) any |= m.u[i];
    return !any;
}
