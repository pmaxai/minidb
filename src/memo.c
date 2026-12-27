/* Results of correlated subqueries kept by what they depend on (memo_find
 * in exec_int.h): (SELECT name FROM c WHERE c.id = o.cust) runs once per
 * customer, not once per order. Binding lists the enclosing queries' columns
 * a subquery reads (Select.outer); equal values of those give equal results
 * within a query, as nothing changes while it runs. A table of results
 * that finds too little is given up. All in the statement arena. */
#include "exec_int.h"
#include "hashmap.h"

#include <string.h>

enum { MOST = 1 << 18, TEXT_MAX = 64, VALUES_MAX = 64, FIRST_LOOK = 1 << 15 };

typedef struct Entry {
    uint64_t hash;
    const Value *vals;
    uint32_t n;
    Value key[]; /* Select.nouter values */
} Entry;

struct Memo {
    Entry **slot;      /* open addressing, mask + 1 places */
    size_t mask, n, asked, hits;
    int nkey;
    bool off;             /* nothing more is kept in slot; only the last result: */
    const Value *vals;    /* (NULL: none; also a list too long to be kept, until the next one comes) */
    size_t nvals;
    Value last[OUTER_MAX];
    char text[OUTER_MAX][TEXT_MAX];
    Value key[OUTER_MAX]; /* the values asked for last */
    uint64_t hash;
    bool usable;
};

void outer_note(Select *q, const Expr *e, int depth, Arena *a) {
    if (q->no_memo) return;
    for (int i = 0; i < q->nouter; i++) {
        if (q->outer[i]->col == e->col && q->outer[i]->depth == depth - 1) return;
    }
    if (q->nouter == OUTER_MAX) {
        q->no_memo = true;
        return;
    }
    if (!q->outer) q->outer = arena_alloc(a, sizeof(Expr *) * OUTER_MAX);
    Expr *c = arena_alloc(a, sizeof *c); /* (as the enclosing query sees it) */
    c->kind = EX_COLUMN;
    c->name = e->name;
    c->col = e->col;
    c->depth = depth - 1;
    q->outer[q->nouter++] = c;
}

void outer_merge(Select *q, const Select *inner, Arena *a) {
    q->no_memo |= inner->no_memo;
    for (int i = 0; i < inner->nouter; i++) outer_note(q, inner->outer[i], inner->outer[i]->depth + 1, a);
}

void outer_unsteady(const EvalCtx *ctx) {
    for (; ctx; ctx = ctx->parent) {
        if (ctx->sel) ctx->sel->no_memo = true;
    }
}

static bool same_key(const Value *a, const Value *b, int n) {
    for (int i = 0; i < n; i++) {
        if (a[i].type != b[i].type) return false;
        if (a[i].type == VT_TEXT) {
            if (a[i].n != b[i].n || memcmp(a[i].u.s, b[i].u.s, a[i].n) != 0) return false;
        } else if (a[i].type != VT_NULL && a[i].u.i != b[i].u.i) {
            return false;
        }
    }
    return true;
}

/* The values of the columns now, in m->key; false: not to be kept. */
static bool make_key(struct Memo *m, EvalCtx *ctx, const Select *q) {
    uint64_t h = 0x9E3779B97F4A7C15ull;
    for (int i = 0; i < q->nouter; i++) {
        Value *v = &m->key[i];
        if (!eval_expr(ctx, q->outer[i], v)) return false;
        uint64_t x;
        if (v->type == VT_NULL) x = 1;
        else if (v->type == VT_INT || v->type == VT_REAL) x = (uint64_t)v->u.i + (uint64_t)v->type;
        else if (v->type == VT_TEXT && v->n <= TEXT_MAX) x = hash_bytes(v->u.s, v->n);
        else return false;
        h = (h ^ x) * 0xFF51AFD7ED558CCDull;
        h ^= h >> 32;
    }
    m->hash = h;
    return true;
}

static bool wanted(const EvalCtx *ctx, const Select *q) {
    const Db *db = ctx->db;
    return db->memo && !db->dry && q->correlated && !q->no_memo && q->nouter;
}

bool memo_find(EvalCtx *ctx, Select *q, const Value **vals, size_t *n) {
    if (!wanted(ctx, q)) return false;
    struct Memo *m = q->memo;
    if (!m || m->nkey != q->nouter) { /* (a part of it that first ran now read another column) */
        m = q->memo = arena_alloc(ctx->arena, sizeof *m);
        m->nkey = q->nouter;
        m->mask = 255;
        m->slot = arena_alloc(ctx->arena, sizeof *m->slot * (m->mask + 1));
    }
    m->usable = make_key(m, ctx, q);
    if (!m->usable) return false;
    if (m->vals && same_key(m->last, m->key, m->nkey)) {
        *vals = m->vals;
        *n = m->nvals;
        return true;
    }
    if (m->off) return false; /* (a lookup by the value, then the condition itself tested on the row found) */
    m->asked++;
    for (size_t i = m->hash & m->mask;; i = (i + 1) & m->mask) {
        const Entry *e = m->slot[i];
        if (!e) break;
        if (e->hash != m->hash || !same_key(e->key, m->key, m->nkey)) continue;
        m->hits++;
        *vals = e->vals;
        *n = e->n;
        return true;
    }
    /* too many different keys (a kept result costs about 0.1 us, a run 0.5 or more) */
    if ((m->asked == FIRST_LOOK && m->hits < FIRST_LOOK / 128) || (m->asked == MOST && m->hits < MOST / 16)) m->off = true;
    return false;
}

static void grow(struct Memo *m, Arena *a) {
    const size_t mask = m->mask * 4 + 3;
    Entry **slot = arena_alloc(a, sizeof *slot * (mask + 1));
    for (size_t j = 0; j <= m->mask; j++) {
        if (!m->slot[j]) continue;
        size_t i = m->slot[j]->hash & mask;
        while (slot[i]) i = (i + 1) & mask;
        slot[i] = m->slot[j];
    }
    m->slot = slot;
    m->mask = mask;
}

bool memo_keeps(const EvalCtx *ctx, const Select *q, size_t n) {
    const struct Memo *m = q->memo;
    return m && wanted(ctx, q) && m->usable && m->nkey == q->nouter && n <= VALUES_MAX && !m->off && m->n < MOST;
}

void memo_drop_last(const Select *q) {
    if (q->memo) q->memo->vals = NULL;
}

void memo_keep(EvalCtx *ctx, Select *q, const Value *vals, size_t n) {
    struct Memo *m = q->memo;
    if (!m || !wanted(ctx, q) || !m->usable || m->nkey != q->nouter) return;
    if (m->off || n > VALUES_MAX) {
        for (int i = 0; i < m->nkey; i++) {
            m->last[i] = m->key[i];
            if (m->key[i].type == VT_TEXT) m->last[i].u.s = memcpy(m->text[i], m->key[i].u.s, m->key[i].n);
        }
        m->vals = vals;
        m->nvals = n;
        return;
    }
    if (m->n == MOST) return;
    if (m->n * 2 > m->mask) grow(m, ctx->arena);
    Entry *e = arena_alloc_raw(ctx->arena, sizeof *e + sizeof(Value) * (size_t)m->nkey);
    e->hash = m->hash;
    e->vals = vals;
    e->n = (uint32_t)n;
    for (int i = 0; i < m->nkey; i++) {
        e->key[i] = m->key[i];
        if (e->key[i].type == VT_TEXT) e->key[i].u.s = arena_strndup(ctx->arena, m->key[i].u.s, m->key[i].n);
    }
    size_t i = m->hash & m->mask;
    while (m->slot[i]) i = (i + 1) & m->mask;
    m->slot[i] = e;
    m->n++;
}
