/* Joined rows without waiting for memory: the columns a query does not
 * read are not copied into the wide row, and while the outermost table's
 * rows are read, the rows the next level will find for the ones that
 * follow are fetched ahead (rows found by their id lie anywhere: 300,000
 * orders of 200,000 customers waited 200 ns each). */
#include "colcache.h"
#include "exec_int.h"

enum { FAR = 6, NEAR = 3, SMALL = 512, CACHED = 8192 /* rows that stay in the cache */, LINE = 64, LOOK = 512, STEP = 64 };

struct JoinAhead {
    int src, col;       /* the key: this column (ncols: the rowid) of the outermost source */
    const Table *inner; /* … is the rowid of a row here; rowids first, first + 1, … without gaps */
    int64_t first;
    Row *const *last;   /* the place fetched last */
    int asked, jumps;   /* of the first LOOK places so many were not near the one before (few: they are read in order, as memory likes it) */
};

/* The columns of source s the query reads, if copying them alone is less
 * work than all (a memcpy). */
static FillCols *few_cols(Arena *a, const Source *s) {
    const Table *t = s->t;
    if (!s->used || t->fts || s->lateral) return NULL;
    int n = 0;
    for (int c = 0; c < t->ncols; c++) n += s->used[c] || c == t->ipk;
    if (n * 2 > t->ncols || t->ncols < 8) return NULL;
    FillCols *f = arena_alloc(a, sizeof *f + sizeof(int) * (size_t)(n + 1));
    for (int c = 0; c < t->ncols; c++) {
        if (s->used[c] || c == t->ipk) f->col[f->n++] = c;
    }
    return f;
}

bool ahead_plan(Scan *sc) {
    const SourceList *sl = sc->sl;
    sc->ahead = NULL;
    sc->cols = NULL;
    size_t rows = 0;
    for (int k = 0; k < sl->n; k++) rows += sl->src[k].t->rows.len;
    if (rows < SMALL || !sc->ctx->sel) return true;
    if (!bind_unrun(sc->ctx)) return false; /* (what subqueries read is known then) */
    Arena *a = sc->ctx->arena;
    sc->cols = arena_alloc(a, sizeof *sc->cols * (size_t)sl->n);
    for (int k = 0; k < sl->n; k++) sc->cols[k] = few_cols(a, &sl->src[k]);
    const int from = sc->ord ? sc->ord[0] : 0, to = sc->ord ? sc->ord[1] : 1;
    const Expr *key = access_rowid_key(sc, to);
    const Table *t = sl->src[to].t;
    if (!key || t->rows.len < CACHED || t->rows.items[t->rows.len - 1]->rowid - t->rows.items[0]->rowid != (int64_t)t->rows.len - 1) return true;
    const int col = access_level_col(sl, from, key);
    if (col < 0) return true;
    sc->ahead = arena_alloc(a, sizeof *sc->ahead);
    *sc->ahead = (struct JoinAhead){.src = from, .col = col, .inner = t, .first = t->rows.items[0]->rowid};
    return true;
}

/* The outermost table's row d rows after the current one, if that is known. */
static const Row *outer_row(const Scan *sc, const struct JoinAhead *ah, size_t d) {
    const Table *t = sc->sl->src[ah->src].t;
    const Scan *o = sc->outer;
    size_t i;
    if (o) {
        if (o->reverse) return NULL;
        if (o->cc_on) {
            if (o->cc_bi + d > o->cc_bn) return NULL;
            i = o->cc_buf[o->cc_bi + d - 1] & ~CC_UNDECIDED;
        } else if (o->ix) {
            if (o->next + d > o->ix_n) return NULL;
            i = o->ix[o->next + d - 1];
        } else {
            i = o->next + d - 1;
            if (o->narrowed && i >= o->end) return NULL;
        }
    } else if (sc->rev0) {
        return NULL;
    } else {
        i = (size_t)sc->pos[ah->src] + d;
        if (ah->src == sc->cover_src) {
            if (i >= sc->cover_n) return NULL;
            i = sc->cover_ix[i];
        } else if (sc->semi_ix && access_level_scans(sc, ah->src)) {
            if (i >= sc->semi_n) return NULL;
            i = sc->semi_ix[i];
        }
    }
    return i < t->rows.len ? t->rows.items[i] : NULL;
}

/* Where the row that row r of the outermost table finds is listed. */
static Row *const *place(const Scan *sc, const struct JoinAhead *ah, const Row *r) {
    if (!r) return NULL;
    const Value v = ah->col == sc->sl->src[ah->src].t->ncols ? v_int(r->rowid) : r->vals[ah->col];
    const uint64_t at = (uint64_t)v.u.i - (uint64_t)ah->first;
    return v.type == VT_INT && at < ah->inner->rows.len ? &ah->inner->rows.items[at] : NULL;
}

void ahead_fetch(Scan *sc) {
    struct JoinAhead *ah = sc->ahead;
    Row *const *at = place(sc, ah, outer_row(sc, ah, FAR));
    if (at) {
        __builtin_prefetch(at);
        if (ah->asked < LOOK) {
            ah->jumps += !ah->last || at > ah->last + STEP || at + STEP < ah->last;
            ah->last = at;
            if (++ah->asked == LOOK && ah->jumps < LOOK / 8) sc->ahead = NULL;
        }
    }
    at = place(sc, ah, outer_row(sc, ah, NEAR));
    if (!at) return;
    __builtin_prefetch(*at);
    __builtin_prefetch((const char *)*at + LINE);
}
