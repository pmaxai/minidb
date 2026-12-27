/* Lookups in a column index by arrays: see colspans.h. */
#include "colspans.h"

#include <math.h>

#include "colcache.h"
#include "colindex_int.h"

struct ColSpans {
    uint64_t version;       /* the table's */
    const uint32_t *pos;    /* the index's entries: row positions */
    int64_t least;
    uint64_t span;          /* values from least to least + span */
    uint32_t *start;        /* the first entry of each; one more at the end */
    const int64_t *second;  /* per entry the second column's value (NULL: not all are integers, or it is not asked for) */
};

enum { SHARE = 32 /* lookups per rows of the table that are worth it */, MIN = ROWS_FROM(256) };

/* Integers alone (nulls: or NULLs)? */
static bool integers(Table *t, int col, bool nulls, ColView *v) {
    size_t kinds[5];
    if (!colcache_view(t, col, v) || v->n < t->rows.len) return false;
    colcache_kinds(v, NULL, 0, t->rows.len, kinds);
    return kinds[1] + (nulls ? kinds[0] : 0) == t->rows.len && kinds[1];
}

static struct ColSpans *spans_new(Table *t, const TableKey *k, bool second, Arena *keep) {
    const ColIndex *ci = colidx_built(t, k);
    const size_t n = t->rows.len;
    ColView a, b;
    if (!ci || !colcache_on() || n >= UINT32_MAX || !integers(t, k->cols[0], true, &a)) return NULL;
    size_t first = 0; /* (the NULLs come before) */
    while (!a.kind[ci->pos[first]]) first++;
    const int64_t least = a.iv[ci->pos[first]];
    const uint64_t span = (uint64_t)a.iv[ci->pos[n - 1]] - (uint64_t)least;
    if (span > 2 * n + 1024) return NULL;
    struct ColSpans *s = arena_alloc(keep, sizeof *s);
    *s = (struct ColSpans){.version = t->version, .pos = ci->pos, .least = least, .span = span};
    s->start = arena_alloc_raw(keep, sizeof *s->start * (span + 2));
    uint64_t next = 0; /* the first value without a start */
    for (size_t i = first; i < n; i++) {
        for (const uint64_t v = (uint64_t)a.iv[ci->pos[i]] - (uint64_t)least; next <= v; next++) s->start[next] = (uint32_t)i;
    }
    s->start[next] = (uint32_t)n;
    if (second && integers(t, k->cols[1], false, &b)) {
        int64_t *v = arena_alloc_raw(keep, sizeof *v * n);
        for (size_t i = 0; i < n; i++) v[i] = b.iv[ci->pos[i]];
        s->second = v;
    }
    if (!rows_threaded) ((ColIndex *)ci)->used = colidx_statement();
    return s;
}

/* The integer v is, or for a bound the one next to it: up or down; false:
 * no number, or too large to tell. */
static bool whole(Value v, int side, int64_t *i) {
    if (v.type == VT_INT) return *i = v.u.i, true;
    if (v.type != VT_REAL || !(fabs(v.u.r) < 0x1p53)) return false;
    const double r = side > 0 ? ceil(v.u.r) : side < 0 ? floor(v.u.r) : v.u.r;
    *i = (int64_t)r;
    return (double)*i == r;
}

/* The first of v[from … to) that is not below x (after: above it). */
static size_t place(const int64_t *v, size_t from, size_t to, int64_t x, bool after) {
    while (from < to) {
        const size_t mid = from + (to - from) / 2;
        if (v[mid] < x || (after && v[mid] == x)) from = mid + 1;
        else to = mid;
    }
    return from;
}

/* false: ask the index. */
static bool look(const struct ColSpans *s, const KeyProbe *q, const uint32_t **pos, size_t *n) {
    int64_t x, y;
    if (q->neq < 1 || !whole(q->eq[0], 0, &x)) return false;
    const uint64_t at = (uint64_t)x - (uint64_t)s->least;
    size_t from = 0, to = 0;
    if (at <= s->span) from = s->start[at], to = s->start[at + 1];
    if (q->neq > 1 || q->lo || q->hi) {
        if (!s->second || q->neq > 2 || (q->neq == 2 && (q->lo || q->hi))) return false;
        const Value *lo = q->neq == 2 ? &q->eq[1] : q->lo, *hi = q->neq == 2 ? &q->eq[1] : q->hi;
        const int side = q->neq != 2;
        if (lo) {
            if (!whole(*lo, side, &y)) return false;
            from = place(s->second, from, to, y, q->lo_strict && q->neq != 2 && (lo->type == VT_INT || (double)y == lo->u.r));
        }
        if (hi) {
            if (!whole(*hi, -side, &y)) return false;
            to = place(s->second, from, to, y, !(q->hi_strict && q->neq != 2 && (hi->type == VT_INT || (double)y == hi->u.r)));
        }
    }
    *pos = s->pos + from;
    *n = to - from;
    return true;
}

bool colfinder_find(ColFinder *f, Table *t, const TableKey *k, const KeyProbe *q, Arena *keep, Arena *a, const uint32_t **pos, size_t *n) {
    if (f->spans && f->spans->version == t->version && look(f->spans, q, pos, n)) return true;
    if (!f->tried && k && q->neq && ++f->asked > MIN + t->rows.len / SHARE) {
        f->tried = true;
        f->spans = spans_new(t, k, k->n > 1 && (q->neq > 1 || q->lo || q->hi), keep);
    }
    return colidx_find(t, k, q, a, pos, n);
}
