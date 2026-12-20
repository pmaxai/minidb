/* Numeric column copies for filters: see colcache.h. */
#include "colcache.h"

#include <stdlib.h>
#include <string.h>

#include "eval.h"
#include "methods.h"
#include "util.h"

/* Blocks of CC_B rows are brought up to date on their own, when a filter
 * first reads them after a change: a scan that stops early (LIMIT) reads
 * only the blocks it reached. */
enum { CC_B = 4096 };

typedef struct ColCache {
    struct ColCache *next;
    int col;
    size_t n, cap;     /* rows covered (t->rows.len when last matched), allocated */
    uint8_t *kind;     /* 0 NULL, 1 integer, 2 real, 3 other */
    int64_t *iv;       /* the integer, or the real's bits */
    Row **rows;        /* the row each position held when read (a reference) */
    uint64_t *bver;    /* per block: Table.version it was read at (UINT64_MAX: never) */
    uint32_t *bnonint; /* per block: rows whose kind is not 1 */
    uint64_t want;     /* colcache_view_cheap found it stale at Table.version want - 1 (0 = never) */
} ColCache;

bool colcache_on(void) {
    static int on = -1;
    if (on < 0) on = strcmp(default_method("filter_scan"), "columns") == 0;
    return on == 1;
}

static size_t nblocks(size_t n) { return (n + CC_B - 1) / CC_B; }

static void cc_resize(ColCache *c, size_t n) {
    if (n <= c->cap) return;
    size_t cap = n + n / 4 + 16, ob = nblocks(c->cap), nb = nblocks(cap);
    c->kind = xrealloc(c->kind, cap);
    c->iv = xrealloc(c->iv, sizeof(int64_t) * cap);
    c->rows = xrealloc(c->rows, sizeof(Row *) * cap);
    for (size_t i = c->cap; i < cap; i++) c->rows[i] = NULL;
    c->bver = xrealloc(c->bver, sizeof(uint64_t) * (nb + 1));
    c->bnonint = xrealloc(c->bnonint, sizeof(uint32_t) * (nb + 1));
    for (size_t b = ob; b <= nb; b++) c->bver[b] = UINT64_MAX;
    c->cap = cap;
}

/* Matches the table's length: positions past it let go of their rows,
 * the blocks around the old and new ends are read again. */
static void cc_len(ColCache *c, const Table *t) {
    size_t n = t->rows.len;
    if (n == c->n) return;
    cc_resize(c, n);
    for (size_t i = n; i < c->n; i++) {
        if (c->rows[i]) row_unref(c->rows[i]);
        c->rows[i] = NULL;
    }
    size_t from = (n < c->n ? n : c->n) / CC_B, to = nblocks(n > c->n ? n : c->n);
    for (size_t b = from; b < to; b++) c->bver[b] = UINT64_MAX;
    c->n = n;
}

static void cc_read(ColCache *c, size_t i, Row *r) {
    r->refs++;
    if (c->rows[i]) row_unref(c->rows[i]);
    c->rows[i] = r;
    Value v = r->vals[c->col];
    if (v.type == VT_NULL) {
        c->kind[i] = 0;
        c->iv[i] = 0;
    } else if (v.type == VT_INT) {
        c->kind[i] = 1;
        c->iv[i] = v.u.i;
    } else if (v.type == VT_REAL) {
        c->kind[i] = 2;
        memcpy(&c->iv[i], &v.u.r, sizeof(double));
    } else {
        c->kind[i] = 3;
        c->iv[i] = 0;
    }
}

/* Block b up to date: rows whose Row pointer changed are read again. */
static void cc_block(ColCache *c, const Table *t, size_t b) {
    if (c->bver[b] == t->version) return;
    size_t lo = b * CC_B, hi = lo + CC_B < c->n ? lo + CC_B : c->n;
    Row *const *items = t->rows.items;
    uint16_t changed[CC_B];
    size_t nc = 0;
    for (size_t i = lo; i < hi; i++) {
        if (c->rows[i] != items[i]) changed[nc++] = (uint16_t)(i - lo);
    }
    for (size_t x = 0; x < nc; x++) {
        if (x + 16 < nc) __builtin_prefetch(items[lo + changed[x + 16]]);
        cc_read(c, lo + changed[x], items[lo + changed[x]]);
    }
    uint32_t nonint = 0;
    for (size_t i = lo; i < hi; i++) nonint += c->kind[i] != 1;
    c->bnonint[b] = nonint;
    c->bver[b] = t->version;
}

static ColCache *cc_get(Table *t, int col) {
    if (col < 0 || col >= t->ncols || t->rows.len >= CC_UNDECIDED) return NULL;
    ColCache *c = t->colcache;
    while (c && c->col != col) c = c->next;
    if (!c) {
        c = xcalloc(1, sizeof *c);
        c->col = col;
        c->next = t->colcache;
        t->colcache = c;
    }
    cc_len(c, t);
    return c;
}

bool colcache_view(Table *t, int col, ColView *v) {
    ColCache *c = cc_get(t, col);
    if (!c) return false;
    for (size_t b = 0; b < nblocks(c->n); b++) cc_block(c, t, b);
    *v = (ColView){c->kind, c->iv, c->n};
    return true;
}

bool colcache_view_cheap(Table *t, int col, ColView *v) {
    if (col < 0 || col >= t->ncols || t->rows.len >= CC_UNDECIDED) return false;
    ColCache *c = t->colcache;
    while (c && c->col != col) c = c->next;
    if (c && c->n == t->rows.len) {
        bool fresh = true;
        for (size_t b = 0; b < nblocks(c->n) && fresh; b++) fresh = c->bver[b] == t->version;
        if (fresh) {
            *v = (ColView){c->kind, c->iv, c->n};
            return true;
        }
    }
    if (c && c->want == t->version + 1) return colcache_view(t, col, v);
    if (!c) {
        c = xcalloc(1, sizeof *c);
        c->col = col;
        c->next = t->colcache;
        t->colcache = c;
    }
    c->want = t->version + 1;
    return false;
}

void colcache_free_all(Table *t) {
    for (ColCache *c = t->colcache, *next; c; c = next) {
        next = c->next;
        for (size_t i = 0; i < c->cap; i++) {
            if (c->rows[i]) row_unref(c->rows[i]);
        }
        free(c->kind);
        free(c->iv);
        free(c->rows);
        free(c->bver);
        free(c->bnonint);
        free(c);
    }
    t->colcache = NULL;
}

/* ---- filtering ---- */

static bool op_holds(OpKind op, int c) {
    switch (op) {
    case OP_EQ: return c == 0;
    case OP_NE: return c != 0;
    case OP_LT: return c < 0;
    case OP_LE: return c <= 0;
    case OP_GT: return c > 0;
    default: return c >= 0;
    }
}

/* 1 passes, 0 fails, -1 undecided (as vecscan's num_test; NULL is
 * undecided with nu). */
static int test_one(const ColCache *c, size_t i, const NumTerm *t, bool nu) {
    uint8_t k = c->kind[i];
    if (k == 0) return nu ? -1 : 0;
    if (k == 3) return -1;
    Value v;
    if (k == 1) {
        v = v_int(c->iv[i]);
    } else {
        double d;
        memcpy(&d, &c->iv[i], sizeof d);
        v = v_real(d);
    }
    return op_holds(t->op, value_compare(v, t->k));
}

/* The first term over [lo, hi) when its column holds only integers and
 * the constant is an integer: one compare per row, no branches. */
static size_t first_int(const ColCache *c, const NumTerm *t, size_t lo, size_t hi, uint32_t *out) {
    const int64_t *iv = c->iv, k = t->k.u.i;
    size_t m = 0;
    switch (t->op) {
    case OP_EQ: for (size_t i = lo; i < hi; i++) { out[m] = (uint32_t)i; m += iv[i] == k; } break;
    case OP_NE: for (size_t i = lo; i < hi; i++) { out[m] = (uint32_t)i; m += iv[i] != k; } break;
    case OP_LT: for (size_t i = lo; i < hi; i++) { out[m] = (uint32_t)i; m += iv[i] < k; } break;
    case OP_LE: for (size_t i = lo; i < hi; i++) { out[m] = (uint32_t)i; m += iv[i] <= k; } break;
    case OP_GT: for (size_t i = lo; i < hi; i++) { out[m] = (uint32_t)i; m += iv[i] > k; } break;
    default: for (size_t i = lo; i < hi; i++) { out[m] = (uint32_t)i; m += iv[i] >= k; } break;
    }
    return m;
}

size_t colcache_filter(Table *t, const NumTerm *nt, int n, size_t lo, size_t hi, bool nulls_undecided,
                       uint32_t *out) {
    enum { MAXT = 8 };
    if (n < 1 || n > MAXT || hi > t->rows.len || lo > hi) return (size_t)-1;
    ColCache *cs[MAXT];
    for (int j = 0; j < n; j++) {
        if (!(cs[j] = cc_get(t, nt[j].col))) return (size_t)-1;
    }
    size_t m = 0;
    for (size_t b0 = lo; b0 < hi;) { /* block by block */
        size_t b = b0 / CC_B, b1 = (b + 1) * CC_B < hi ? (b + 1) * CC_B : hi;
        for (int j = 0; j < n; j++) cc_block(cs[j], t, b);
        size_t start = m;
        if (cs[0]->bnonint[b] == 0 && nt[0].k.type == VT_INT) {
            m += first_int(cs[0], &nt[0], b0, b1, out + m);
        } else {
            for (size_t i = b0; i < b1; i++) {
                int r = test_one(cs[0], i, &nt[0], nulls_undecided);
                if (r) out[m++] = (uint32_t)i | (r < 0 ? CC_UNDECIDED : 0);
            }
        }
        for (int j = 1; j < n; j++) { /* the other terms narrow the block's list */
            size_t o = start;
            for (size_t x = start; x < m; x++) {
                uint32_t p = out[x], i = p & ~CC_UNDECIDED;
                int r = test_one(cs[j], i, &nt[j], nulls_undecided);
                if (r == 0) continue;
                out[o++] = r < 0 ? (p | CC_UNDECIDED) : p;
            }
            m = o;
        }
        b0 = b1;
    }
    return m;
}

/* ---- terms ---- */

static bool term_of(EvalCtx *ctx, const Expr *w, const Table *t, NumTerm *out) {
    if (w->kind != EX_BINARY) return false;
    OpKind op = w->op;
    if (op != OP_EQ && op != OP_NE && op != OP_LT && op != OP_LE && op != OP_GT && op != OP_GE) return false;
    const Expr *c = w->a, *k = w->b;
    if (c->kind != EX_COLUMN) { /* constant op column: flip */
        c = w->b;
        k = w->a;
        op = op == OP_LT ? OP_GT : op == OP_LE ? OP_GE : op == OP_GT ? OP_LT : op == OP_GE ? OP_LE : op;
    }
    if (c->kind != EX_COLUMN || c->depth != 0 || c->col < 0 || c->col >= t->ncols || !k->konst) return false;
    if (col_cmp_aff(t, c->col) == AFF_TEXT) return false;
    DbError *saved = ctx->err, scratch = {0};
    ctx->err = &scratch;
    Value v;
    bool ok = eval_expr(ctx, k, &v);
    ctx->err = saved;
    if (!ok || (v.type != VT_INT && v.type != VT_REAL)) return false;
    *out = (NumTerm){c->col, op, v};
    return true;
}

/* The AND chain's terms in evaluation order (left first). */
static void chain(const Expr *w, const Expr **terms, int *n, int max) {
    if (w->kind == EX_BINARY && w->op == OP_AND && !w->negated) {
        chain(w->a, terms, n, max);
        chain(w->b, terms, n, max);
        return;
    }
    if (*n < max) terms[*n] = w;
    (*n)++;
}

int colcache_terms(EvalCtx *ctx, const Expr *w, const Table *t, NumTerm *out, int max, bool *all) {
    enum { MAXC = 64 };
    const Expr *terms[MAXC];
    int n = 0, k = 0;
    *all = false;
    if (!w) return 0;
    chain(w, terms, &n, MAXC);
    if (n > MAXC) return 0;
    while (k < n && k < max && term_of(ctx, terms[k], t, &out[k])) k++;
    *all = k == n;
    return k;
}
