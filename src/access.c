/* Access paths of joins: how each level of a nested-loop join finds its
 * rows (see exec_int.h). Per level, the best AND-term of its ON (and of
 * WHERE, unless the level is a LEFT JOIN) is used:
 *   rowid / INTEGER PRIMARY KEY = key   → binary search (rows in rowid order)
 *   indexed column = key                → column index (colindex.h), by all
 *                                         its columns there is one for (joinkeys.h)
 *   any other equality                 → a hash table (hashjoin.h)
 *   an OR of such                      → one after the other (joinor.c)
 * where key is a constant, an outer query's column, or a column of an
 * earlier level. The key is evaluated each time the level restarts and
 * converted as SQLite's comparison affinity converts it. ON and WHERE are
 * still applied to every row, so a path only skips rows that cannot
 * match; when a path can't be used this round, the level is scanned. */
#include "access_int.h"
#include "colcache.h"
#include "colindex.h"
#include "joinbounds.h"
#include "labels.h"
#include "util.h"
#include "vecscan.h"

#include <stdint.h>
#include <string.h>

static bool num_aff(int a) {
    return a == AFF_NUMERIC || a == AFF_INTEGER || a == AFF_REAL;
}

/* Affinity of an expression for comparisons (-1 = none), as eval.c. */
int access_expr_aff(const Expr *e) {
    while (e->kind == EX_COLLATE) e = e->a;
    if (e->kind == EX_COLUMN) return e->aff;
    if (e->kind == EX_CAST) return e->cast_aff;
    return e->kind == EX_SUBQUERY ? expr_affinity_of(e) : -1;
}

/* Which column of level k e is: 0..ncols-1, ncols for the rowid, -1 if
 * e is not a column of level k. */
int access_level_col(const SourceList *sl, int k, const Expr *e) {
    if (e->kind != EX_COLUMN || e->depth != 0) return -1;
    const Source *s = &sl->src[k];
    if (e->col < s->base || e->col > s->base + s->t->ncols) return -1;
    return e->col - s->base;
}

/* The source a wide-row column belongs to (its rowid slot included). */
int access_src_of_col(const SourceList *sl, int col) {
    for (int s = 0; s < sl->n; s++) {
        if (col >= sl->src[s].base && col <= sl->src[s].base + sl->src[s].t->ncols) return s;
    }
    return -1;
}

bool access_key_ok(const SourceList *sl, const int *lvl, int k, const Expr *e) {
    if (!e || e->konst) return true;
    if (e->kind == EX_COLUMN && lvl && e->depth == 0) {
        int s = access_src_of_col(sl, e->col);
        return s >= 0 && lvl[s] < lvl[k];
    }
    if (e->kind == EX_COLUMN) return e->depth > 0 || (e->col >= 0 && e->col < sl->src[k].base);
    if (e->kind == EX_SUBQUERY && !e->rown) { /* (a value for each row of the levels before) */
        const uint32_t r = access_reads(sl, e);
        for (int s = 0; s < sl->n && r != UINT32_MAX; s++) {
            if ((r >> s & 1) && (lvl ? lvl[s] >= lvl[k] : s >= k)) return false;
        }
        return r != UINT32_MAX;
    }
    if (e->sub || e->kind == EX_EXISTS || e->win || e->kind == EX_MATCH || e->kind == EX_FTS_AUX || e->kind == EX_STAR) return false;
    if (e->kind == EX_FUNC && !e->fdef) return false; /* aggregates and the like */
    if (!access_key_ok(sl, lvl, k, e->a) || !access_key_ok(sl, lvl, k, e->b) || !access_key_ok(sl, lvl, k, e->c)) return false;
    for (int i = 0; i < e->nargs; i++) {
        if (!access_key_ok(sl, lvl, k, e->args[i])) return false;
    }
    return true;
}

/* Is w `a = b`, or `a IS b` (two NULLs are equal then) with neither a
 * constant? */
bool access_is_equal(const Expr *w) {
    return w->kind == EX_BINARY && (w->op == OP_EQ || (w->op == OP_IS && !w->a->konst && !w->b->konst));
}

/* Would `column = key` convert the column's values (affinity col_aff)?
 * Then no index on it can look them up. */
bool access_conv_col(int col_aff, const Expr *key) {
    const int k = access_expr_aff(key);
    return (num_aff(k) && !num_aff(col_aff)) || (col_aff == -1 && k == AFF_TEXT);
}

/* An index lookup on col of a statement temp table (SQLite builds such
 * automatic indexes for joins on views and subqueries); the plain index
 * is added on first use. When the comparison would convert the column
 * side (conv, under key affinity key_aff), raw-value lookups find the same
 * rows only if no stored value changes: no TEXT under a numeric key, no
 * numbers under a TEXT key. */
static bool auto_index_add(Table *t, int col, int key_aff, bool conv) {
    if (!t->auto_index) return false;
    for (size_t i = 0; conv && i < t->rows.len; i++) {
        ValueType ty = t->rows.items[i]->vals[col].type;
        if (num_aff(key_aff) && ty == VT_TEXT) return false;
        if (key_aff == AFF_TEXT && (ty == VT_INT || ty == VT_REAL)) return false;
    }
    if (colidx_covers(t, col)) return true;
    TableKey k = {.cols = xmalloc(sizeof(int)), .n = 1}; /* automatic: never listed */
    k.cols[0] = col;
    vec_push(&t->indexes, k);
    return true;
}

static bool eq_term(const SourceList *sl, const int *lvl, int k, const Expr *w, LevelPath *p) {
    if (!access_is_equal(w)) return false;
    Table *t = sl->src[k].t;
    for (int side = 0; side < 2; side++) {
        const Expr *c = side ? w->b : w->a, *key = side ? w->a : w->b;
        int col = access_level_col(sl, k, c);
        if (col < 0 || !access_key_ok(sl, lvl, k, key)) continue;
        bool rowid = col == t->ncols || col == t->ipk;
        if (w->coll && !rowid) continue; /* (indexes are in BINARY order; a rowid is no text) */
        int fa = rowid ? AFF_INTEGER : c->aff, fb = access_expr_aff(key);
        const bool conv = access_conv_col(fa, key);
        if (!rowid && t->auto_index) {
            if (!auto_index_add(t, col, fb, conv)) continue;
        } else if (conv) {
            continue;
        } else if (!rowid && !colidx_covers(t, col)) {
            /* a stored table without an index on col: an automatic one
             * (SQLite builds a transient automatic index here); it is
             * sorted the second time a lookup wants it */
            if (t->rows.len < ROWS_FROM(256)) continue;
            colidx_auto_add(t, col);
        }
        memset(p, 0, sizeof *p);
        p->kind = rowid ? LP_ROWID : LP_INDEX;
        p->col = col;
        p->key = key;
        p->term = w;
        p->to_num = num_aff(fa) && !num_aff(fb);
        p->to_text = fa == AFF_TEXT && fb == -1;
        p->nulls = w->op == OP_IS;
        return true;
    }
    return false;
}

/* Only columns of source k, constants and enclosing queries' columns. */
bool access_local_to(const SourceList *sl, int k, const Expr *e) {
    if (!e || e->konst) return true;
    if (e->kind == EX_COLUMN) return e->depth > 0 || access_src_of_col(sl, e->col) == k;
    if (e->sub || e->kind == EX_SUBQUERY || e->kind == EX_EXISTS || e->win || e->kind == EX_MATCH) return false;
    if (e->kind == EX_FTS_AUX && e->fts_slot != &sl->src[k].match) return false; /* (a search's rank, of that table's rows) */
    if (!access_local_to(sl, k, e->a) || !access_local_to(sl, k, e->b) || !access_local_to(sl, k, e->c)) return false;
    for (int i = 0; i < e->nargs; i++) {
        if (!access_local_to(sl, k, e->args[i])) return false;
    }
    return true;
}

/* An equality that no index looks up: level k's side goes into a hash table
 * (hashjoin.h). With a key from earlier levels rather than a constant one. */
static void hash_term(Scan *sc, int k, const Expr *w, LevelPath *p) {
    if (!w) return;
    if (w->kind == EX_BINARY && w->op == OP_AND) {
        hash_term(sc, k, w->a, p);
        hash_term(sc, k, w->b, p);
        return;
    }
    if (!access_is_equal(w) || (p->kind == LP_HASH && !p->key->konst)) return;
    for (int side = 0; side < 2; side++) {
        const Expr *own = side ? w->b : w->a, *key = side ? w->a : w->b;
        if (!access_local_to(sc->sl, k, own) || !access_key_ok(sc->sl, sc->lvl, k, key) || !join_hash_usable(own, key)) continue;
        if (p->kind == LP_HASH && key->konst) continue;
        memset(p, 0, sizeof *p);
        p->kind = LP_HASH;
        p->col = access_level_col(sc->sl, k, own);
        p->key = key;
        p->hash = join_hash_new(sc->ctx->arena, own, key, w->coll, w->op == OP_IS);
        return;
    }
}

/* The other equalities of w that a hash table can look up. */
static void hash_also(const Scan *sc, int k, const Expr *w, JoinHash *h) {
    if (!w) return;
    if (w->kind == EX_BINARY && w->op == OP_AND) {
        hash_also(sc, k, w->a, h);
        hash_also(sc, k, w->b, h);
        return;
    }
    if (!access_is_equal(w)) return;
    for (int side = 0; side < 2; side++) {
        const Expr *own = side ? w->b : w->a, *key = side ? w->a : w->b;
        if (key->konst || !access_local_to(sc->sl, k, own) || !access_key_ok(sc->sl, sc->lvl, k, key) || !join_hash_usable(own, key)) continue;
        join_hash_also(h, own, key, w->coll, w->op == OP_IS);
        return;
    }
}

/* Keeps in *best the most selective usable term of the AND chain w. */
static void find_terms(const Scan *sc, int k, const Expr *w, LevelPath *best) {
    if (!w) return;
    if (w->kind == EX_BINARY && w->op == OP_AND) {
        find_terms(sc, k, w->a, best);
        find_terms(sc, k, w->b, best);
        return;
    }
    LevelPath p;
    if (eq_term(sc->sl, sc->lvl, k, w, &p) && p.kind > best->kind) *best = p;
}

/* The hash table level k can be looked up by, if any (p: LP_SCAN before). */
static void find_hash(Scan *sc, int k, const Expr *where, LevelPath *p) {
    const SourceList *sl = sc->sl;
    const Table *t = sl->src[k].t;
    if (t->rows.len < ROWS_FROM(16) || t->gen || t->stream) return;
    for (int j = 1; j < sl->n; j++) hash_term(sc, k, access_cond(sc, where, k, j), p);
    hash_term(sc, k, access_cond(sc, where, k, 0), p);
}

/* ---- rows in the order of SQLite's automatic indexes ----
 * A level without an index of its own that SQLite expects to start often
 * gets an automatic one there: the columns looked up, then the others the
 * query reads, so equal keys come sorted by those (then by rowid). Nothing
 * says so in SQL, but group_concat, LIMIT and rows without ORDER BY show
 * it. Small tables take that order here too. */
enum { ORDERED_MAX = 4096, ORDERED_AGAIN = 256 /* a subquery's, sorted in each run */ };

static void plan_ordered(Scan *sc, int k, const bool *keys, const Expr *where, LevelPath *p) {
    const Source *s = &sc->sl->src[k];
    Table *t = s->t;
    if (p->kind == LP_ROWID || (p->kind == LP_INDEX && !t->auto_index && colidx_of(t, p->col))) return;
    if (t->rows.len < 2 || t->rows.len > (sc->ctx->parent ? ORDERED_AGAIN : ORDERED_MAX) || t->gen || t->stream) return;
    const LevelPath was = *p;
    memset(p, 0, sizeof *p);
    find_hash(sc, k, where, p);
    if (p->kind == LP_SCAN && t->rows.len >= 16) { /* (no hash table: leave it as it was, but for an OR) */
        struct SidesLevel *sides = was.kind == LP_SCAN ? sides_level_find(sc, k) : NULL;
        *p = was;
        if (!sides) return;
        *p = (LevelPath){.kind = LP_SIDES, .sides = sides};
    }
    p->by = arena_alloc(sc->ctx->arena, sizeof *p->by * (size_t)(t->ncols + 1));
    for (int c = 0; c < t->ncols; c++) p->by[c] = keys[c]; /* (which others are read is known when all is bound) */
    p->nby = -1;
}

/* For by_columns' qsort. */
static _Thread_local const Table *by_table;
static _Thread_local const LevelPath *by_path;

static int by_columns(const void *a, const void *b) {
    const uint32_t i = *(const uint32_t *)a, j = *(const uint32_t *)b;
    const Row *x = by_table->rows.items[i], *y = by_table->rows.items[j];
    for (int c = 0; c < by_path->nby; c++) {
        const int d = value_compare(x->vals[by_path->by[c]], y->vals[by_path->by[c]]);
        if (d) return d;
    }
    return (i > j) - (i < j);
}

/* Is column c in the automatic index on that table? */
static bool held(const Source *s, int c) { return s->used[c] || s->t->cols[c].kept || labels_hold(s->t, c); }

static void make_order(Scan *sc, int k, LevelPath *p) {
    const Source *s = &sc->sl->src[k];
    const Table *t = s->t;
    if (!bind_unrun(sc->ctx)) {
        sc->level_failed = true;
        return;
    }
    int n = 0;
    for (int c = 0; c < t->ncols; c++) {
        const bool key = p->by[c];
        if (held(s, c) && !key) p->by[n++] = c;
    }
    p->nby = n;
    if (!n) {
        p->by = NULL;
        return;
    }
    const size_t rows = t->rows.len;
    p->order = arena_alloc_raw(sc->ctx->arena, sizeof *p->order * rows);
    for (size_t i = 0; i < rows; i++) p->order[i] = (uint32_t)i;
    by_table = t;
    by_path = p;
    qsort(p->order, rows, sizeof *p->order, by_columns);
    if (p->hash) join_hash_ordered(p->hash, p->order);
}

/* A copy of the rows of src, sorted by the columns read other than keys. */
Table *table_in_line(EvalCtx *ctx, const Source *src, const bool *keys) {
    Db *db = ctx->db;
    const Table *t = src->t;
    LevelPath p = {.by = arena_alloc(ctx->arena, sizeof *p.by * (size_t)(t->ncols + 1))};
    for (int c = 0; c < t->ncols; c++) {
        if (held(src, c) && !keys[c]) p.by[p.nby++] = c;
    }
    if (!p.nby) return NULL;
    const size_t rows = t->rows.len;
    uint32_t *order = arena_alloc_raw(ctx->arena, sizeof *order * rows);
    for (size_t i = 0; i < rows; i++) order[i] = (uint32_t)i;
    by_table = t;
    by_path = &p;
    qsort(order, rows, sizeof *order, by_columns);
    size_t same = 0;
    while (same < rows && order[same] == same) same++;
    if (same == rows) return NULL;
    Table *to = table_new(t->name);
    vec_push(&db->temps, to);
    to->auto_index = t->auto_index;
    to->expected = t->expected;
    for (int c = 0; c < t->ncols; c++) {
        table_add_column(to, t->cols[c].name, "");
        to->cols[c].aff = t->cols[c].aff;
        to->cols[c].no_aff = t->cols[c].no_aff;
        to->cols[c].coll = t->cols[c].coll;
    }
    RowBulk b = {0};
    for (size_t i = 0; i < rows; i++) table_insert_bulk(&b, to, ((const Row *)t->rows.items[order[i]])->vals, (int64_t)i + 1);
    row_bulk_end(&b);
    return to;
}

bool level_path_for(Scan *sc, int k, const Expr *w, LevelPath *p) {
    memset(p, 0, sizeof *p);
    find_terms(sc, k, w, p);
    if (p->kind != LP_ROWID) {
        KeyedLevel *by = keyed_level_for(sc, k, w, p->kind == LP_INDEX && colidx_of(sc->sl->src[k].t, p->col) ? p->col : -1);
        if (by) *p = (LevelPath){.kind = LP_INDEX, .keyed = by};
    }
    if (p->kind == LP_SCAN) hash_term(sc, k, w, p);
    if (p->kind == LP_SCAN && (p->range = range_level_for(sc, k, w)) != NULL) p->kind = LP_RANGE;
    return p->kind != LP_SCAN;
}

/* The rows found, in ascending order, as p->order has them. */
static void by_rank(Scan *sc, int k, LevelPath *p) {
    const size_t rows = sc->sl->src[k].t->rows.len;
    if (!p->rank) {
        p->rank = arena_alloc_raw(sc->ctx->arena, sizeof *p->rank * rows);
        for (size_t i = 0; i < rows; i++) p->rank[p->order[i]] = (uint32_t)i;
    }
    if (p->n > p->room) p->sorted = arena_alloc_raw(sc->ctx->arena, sizeof *p->sorted * (p->room = p->n * 2));
    for (size_t i = 0; i < p->n; i++) p->sorted[i] = p->rank[p->list[i]];
    u32_sort(p->sorted, p->n);
    for (size_t i = 0; i < p->n; i++) p->sorted[i] = p->order[p->sorted[i]];
    p->list = p->sorted;
}

/* Does the path look up one constant by an index, and find more rows than
 * `most`: more than it is worth when something else can find them? */
static bool finds_more(Scan *sc, int k, const LevelPath *p, size_t most) {
    Table *t = sc->sl->src[k].t;
    Value key;
    const uint32_t *rows;
    size_t n;
    if (p->kind == LP_INDEX && p->keyed) return keyed_level_fixed(p->keyed) && keyed_level_rows(sc, k, p->keyed, &rows, &n) && n > most;
    if (p->kind != LP_INDEX || !p->key->konst || !eval_quiet(sc->ctx, p->key, &key) || key.type == VT_NULL) return false;
    if (p->to_num && key.type == VT_TEXT) key = apply_affinity(sc->ctx->arena, key, AFF_NUMERIC);
    else if (p->to_text) key = apply_affinity(sc->ctx->arena, key, AFF_TEXT);
    return colidx_equal(t, p->col, key, sc->ctx->arena, &rows, &n) && n > most;
}

static bool many_found(Scan *sc, int k, const LevelPath *p) { return finds_more(sc, k, p, sc->sl->src[k].t->rows.len / 16); }

static bool ends_early(const Scan *sc) { /* (the first rows by a rowid or an index may be all that is asked for) */
    const Expr *e = sc->sorts_by;
    if (sc->may_stop) return true;
    if (!e || !sc->ctx->sel || !sc->ctx->sel->limit || e->kind != EX_COLUMN || e->depth) return false;
    const int s = access_src_of_col(sc->sl, e->col), c = s < 0 ? -1 : access_level_col(sc->sl, s, e);
    const Table *t = c < 0 ? NULL : sc->sl->src[s].t;
    return t && (c == t->ncols || c == t->ipk || colidx_of(t, c));
}

/* An index of long texts takes a dozen looks at rows all over memory to find
 * one: a hash table, made in the time of some lookups per hundred rows, is
 * better when a good part of as many rows as there are asks. */
static void hash_long_texts(Scan *sc, int k, const Expr *where, LevelPath *p) {
    const Table *t = sc->sl->src[k].t, *o = sc->sl->src[sc->ord ? sc->ord[0] : 0].t;
    enum { MANY = ROWS_FROM(LARGE_TABLE_ROWS), LOOK = 16, SHORT = 7 };
    if (t->rows.len < MANY || p->nulls || o->gen || o->stream || ends_early(sc)) return;
    size_t longer = 0;
    for (size_t i = 0; i < LOOK; i++) {
        const Value *v = &t->rows.items[t->rows.len / LOOK * i]->vals[p->col];
        longer += v->type == VT_TEXT && v->n > SHORT;
    }
    if (longer < LOOK / 2 || own_share(sc, sc->ord ? sc->ord[0] : 0) * (double)o->rows.len * 8 < (double)t->rows.len) return;
    LevelPath h = {.kind = LP_SCAN};
    find_hash(sc, k, where, &h);
    if (h.kind == LP_HASH && h.col == p->col && !h.key->konst) *p = h;
}

/* A level with several equalities, b.cust = a.cust AND b.day = a.day - 1, of
 * which p has one: a hash table of all of them, if p would find many rows
 * each time, all to be tested, and often enough. */
static void hash_several(Scan *sc, int k, const Expr *where, LevelPath *p) {
    enum { MANY = 16 };
    const Table *t = sc->sl->src[k].t, *o = sc->sl->src[sc->ord ? sc->ord[0] : 0].t;
    if (p->keyed || p->key->konst || (p->kind == LP_INDEX && (p->by || t->rows.len < ROWS_FROM(256) || o->gen || o->stream || ends_early(sc)))) return;
    const double found = p->kind == LP_INDEX ? own_per_key(t, p->col, sc->ctx->arena) : 0;
    if (p->kind == LP_INDEX && found < MANY) return;
    LevelPath h = {.kind = LP_SCAN};
    find_hash(sc, k, where, &h);
    if (h.kind != LP_HASH || h.key->konst) return;
    for (int j = 1; j < sc->sl->n; j++) hash_also(sc, k, access_cond(sc, where, k, j), h.hash);
    hash_also(sc, k, access_cond(sc, where, k, 0), h.hash);
    if (join_hash_keys(h.hash) < 2) return;
    if (p->kind == LP_INDEX) {
        const double starts = own_share(sc, sc->ord ? sc->ord[0] : 0) * (double)o->rows.len;
        if (found * starts < MANY * (double)t->rows.len) return;
        *p = h;
    }
    p->hash = h.hash;
}

enum { NEAR_FROM = 8 /* rows of an index: distances computed together */, FOUND_FEW = 32 /* rows by a constant: to test an OR on them is faster than to look its sides up */ };

/* Do the sides of an OR find far fewer rows than p, an equality beside it? */
static bool fewer(const Scan *sc, int k, const struct SidesLevel *sides, const LevelPath *p) {
    const Table *t = sc->sl->src[k].t;
    if (t->rows.len < LARGE_TABLE_ROWS || p->keyed || p->col < 0 || p->key->konst) return false;
    const double found = own_per_key(t, p->col, sc->ctx->arena);
    return found > FOUND_FEW && sides_level_expected(sc, k, sides) * 4 < found;
}

void access_plan_join(Scan *sc, const Expr *where) {
    if (sc->led_was) access_order_as(sc, sc->led_was);
    const SourceList *sl = sc->sl;
    LevelPath *paths = arena_alloc(sc->ctx->arena, sizeof(LevelPath) * (size_t)sl->n);
    bool any = false;
    for (int k = 0; k < sl->n; k++) {
        LevelPath *p = &paths[k];
        p->kind = LP_SCAN;
        /* (the outermost table: access_plan_outer; a scan per outer row
         * costs a small table's size in ON tests; lateral rows change) */
        if ((sc->lvl ? sc->lvl[k] == 0 : k == 0) || sl->src[k].t->rows.len < 2 || sl->src[k].lateral) continue;
        for (int j = 1; j < sl->n; j++) find_terms(sc, k, access_cond(sc, where, k, j), p);
        find_terms(sc, k, access_cond(sc, where, k, 0), p);
        if (!sc->fills[k]) find_terms(sc, k, sc->derived, p);
        if (p->kind == LP_SCAN) find_hash(sc, k, where, p);
        if (sc->autos && sc->autos[k]) plan_ordered(sc, k, sc->autos[k], where, p);
        if (p->kind != LP_ROWID && !p->by) {
            KeyedLevel *by = keyed_level_find(sc, k, where, p->kind == LP_INDEX && colidx_of(sl->src[k].t, p->col) ? p->col : -1);
            if (by) *p = (LevelPath){.kind = LP_INDEX, .keyed = by};
        }
        if (p->kind == LP_INDEX && !p->keyed && !p->by) hash_long_texts(sc, k, where, p);
        if (p->kind == LP_INDEX || p->kind == LP_HASH) hash_several(sc, k, where, p);
        if (!p->by && !sc->rj && sl->src[k].t->rows.len > ORDERED_MAX && many_found(sc, k, p)) {
            LevelPath *h = arena_alloc(sc->ctx->arena, sizeof *h);
            find_hash(sc, k, where, h);
            if (h->kind == LP_HASH && !h->key->konst) p->other = h;
        }
        if (p->kind == LP_HASH && !p->by && !sc->rj && p->key->konst) memset(p, 0, sizeof *p); /* (a term on this table alone: early_own has it) */
        if (p->kind == LP_SCAN && !p->by && (p->match = match_level_find(sc, k, where)) != NULL) {
            p->kind = LP_MATCH;
            p->term = match_level_term(p->match);
        }
        if (!p->by && p->kind != LP_ROWID && p->kind != LP_MATCH) {
            struct SidesLevel *sides = sides_level_find(sc, k);
            if (sides && ((sc->or_order && sc->or_order[k]) || p->kind == LP_SCAN || finds_more(sc, k, p, FOUND_FEW) || fewer(sc, k, sides, p))) *p = (LevelPath){.kind = LP_SIDES, .sides = sides};
        }
        if (!p->by && (p->kind == LP_SCAN || many_found(sc, k, p))) {
            struct NearLevel *near = near_level_find(sc, k, where);
            if (near) *p = (LevelPath){.kind = LP_NEAR, .near = near, .mask = early_own(sc, k)};
        }
        if (p->kind == LP_SCAN && !p->by && (p->range = range_level_find(sc, k, where)) != NULL) p->kind = LP_RANGE;
        if (!p->by && (p->kind == LP_INDEX || p->kind == LP_HASH)) p->close = near_level_find(sc, k, where);
        const bool many = p->kind == LP_SCAN || (p->kind == LP_RANGE && range_level_one_side(p->range));
        if (many && !sl->src[k].t->gen && !sl->src[k].t->stream) p->mask = early_own(sc, k);
        p->bounds = level_bounds_find(sc, k, where, p);
        any = any || p->bounds || p->kind != LP_SCAN || p->by || p->mask || (sc->by_key && sc->by_key[k]) || (sc->backs >> (k & 31) & 1); /* (in the order of an index that holds all it reads) */
    }
    sc->paths = any ? paths : NULL;
    for (int k = 0; k < sl->n; k++) {
        if (paths[k].bounds) sc->by_bounds |= level_bounds_bits(sc, paths[k].bounds);
        if (paths[k].other) continue;
        sc->by_paths |= access_term_bit(sc, paths[k].term);
        if (paths[k].kind == LP_RANGE) sc->by_paths |= range_level_bits(sc, paths[k].range);
        if (paths[k].keyed) sc->by_paths |= keyed_level_bits(sc, paths[k].keyed);
    }
}

bool access_level_scans(const Scan *sc, int k) {
    if (sc->outer && sc->outer->narrowed && k == (sc->ord ? sc->ord[0] : 0)) return false;
    return !sc->paths || sc->paths[k].kind == LP_SCAN;
}

bool access_level_by_rowid(const Scan *sc, int k) {
    Table *t = sc->sl->src[k].t;
    if (t->gen || t->stream || sc->sl->src[k].lateral || !colidx_rowid_ordered(t) || (sc->backs >> (k & 31) & 1) || (sc->by_key && sc->by_key[k]) || sc->cover_src == k) return false;
    if (!sc->paths) return true;
    const LevelPath *p = &sc->paths[k];
    if (p->by || p->order || p->other) return false;
    return p->kind == LP_SCAN || p->kind == LP_ROWID || (p->kind == LP_RANGE && range_level_by_rowid(p->range));
}

/* The first of list's n ascending positions that is not below pos. */
static size_t first_from(const uint32_t *list, size_t n, size_t pos) {
    size_t lo = 0;
    while (lo < n) {
        const size_t mid = lo + (n - lo) / 2;
        if (list[mid] < pos) lo = mid + 1;
        else n = mid;
    }
    return lo;
}

static void range_start(Scan *sc, int k, LevelPath *p) {
    const uint64_t bit = 1ull << (k & 63);
    const RangeRows r = range_level_rows(sc, k, p->range);
    if (r.how == RANGE_UNKNOWN) {
        sc->unsure |= bit;
        return;
    }
    sc->unsure &= ~bit;
    if (r.how == RANGE_LIST) {
        p->mode = LM_LIST;
        p->list = r.list;
        p->n = r.n;
    } else if (p->own) { /* (those of the span among the rows that pass the table's own terms) */
        const size_t from = first_from(p->own, p->nown, r.from);
        p->list = p->own + from;
        p->n = first_from(p->own, p->nown, r.to) - from;
    } else {
        p->mode = LM_RANGE;
        p->from = r.from;
        p->to = r.to;
    }
}

/* The rows found in the order of SQLite's index (ours may be another one, and has no DESC). */
static void order_rows(Scan *sc, const Table *t, const TableKey *key, LevelPath *p) {
    if (rows_in_key_order(t, key, p->list, p->n)) return;
    if (p->n > p->room) p->sorted = arena_alloc_raw(sc->ctx->arena, sizeof *p->sorted * (p->room = p->n * 2));
    memcpy(p->sorted, p->list, sizeof *p->sorted * p->n);
    rows_by_key(t, key, p->sorted, p->n);
    p->list = p->sorted;
}

/* The rows that pass the terms on table k alone, if there are few: only
 * their distances count then. */
static void own_few(Scan *sc, int k, LevelPath *p, size_t few) {
    p->own = early_list(sc, k, p->mask, NULL, &p->nown);
    if (p->own && p->nown > few) p->own = NULL;
    if (p->own) sc->by_lists |= p->mask;
}

void level_path_rows(Scan *sc, int k, LevelPath *p) {
    Table *t = sc->sl->src[k].t;
    EvalCtx *ctx = sc->ctx;
    if (p->other && ++p->starts > 2) {
        *p = *p->other;
        sc->unsure |= 1ull << (k & 63);
    }
    p->mode = LM_ALL;
    if (p->by && !p->order) make_order(sc, k, p);
    if (p->order) { /* (all of them, but for a hash table) */
        p->mode = LM_LIST;
        p->list = p->order;
        p->n = t->rows.len;
    }
    if (p->kind == LP_SCAN || p->kind == LP_RANGE) {
        if (p->mask && ++p->starts == 2 && (p->own = early_list(sc, k, p->mask, p->order, &p->nown)) != NULL) sc->by_lists |= p->mask;
        if (p->own) {
            p->mode = LM_LIST;
            p->list = p->own;
            p->n = p->nown;
        }
        if (p->kind == LP_RANGE) range_start(sc, k, p);
        return;
    }
    if (p->kind == LP_HASH) {
        if (join_hash_rows(sc, k, p->hash, &p->list, &p->n)) p->mode = LM_LIST;
        return;
    }
    if (p->kind == LP_SIDES) {
        if (sides_level_rows(sc, k, p->sides, &p->list, &p->n)) {
            p->mode = LM_LIST;
            if (p->order && p->n > 1) by_rank(sc, k, p);
        }
        sc->unsure &= ~(1ull << (k & 63)); /* (no condition is known to hold: all are tested) */
        return;
    }
    if (p->kind == LP_NEAR) {
        const size_t few = t->rows.len / 8;
        const bool asked = p->starts > 0; /* (the terms cost more to test than a few scans of the vectors) */
        if (p->mask && !asked && p->work > few) p->starts = 1, own_few(sc, k, p, few);
        if (near_level_rows(sc, k, p->near, p->own, p->nown, &p->list, &p->n)) p->mode = LM_LIST;
        p->work += t->rows.len / 128 + p->n;
        if (p->mask && !p->starts && (p->mode == LM_ALL || p->n > few)) p->starts = 1, own_few(sc, k, p, few);
        if (p->own && (p->mode == LM_ALL || p->n > p->nown)) p->mode = LM_LIST, p->list = p->own, p->n = p->nown;
        return;
    }
    if (p->kind == LP_MATCH) {
        bool exact = false;
        if (match_level_rows(sc, k, p->match, &p->list, &p->n, &exact)) p->mode = LM_LIST;
        if (exact) sc->unsure &= ~(1ull << (k & 63));
        else sc->unsure |= 1ull << (k & 63);
        return;
    }
    Value key;
    sc->unsure |= 1ull << (k & 63); /* (until the rows of exactly this key are found) */
    if (p->keyed) {
        if (!keyed_level_rows(sc, k, p->keyed, &p->list, &p->n)) return;
        p->mode = LM_LIST;
        sc->unsure &= ~(1ull << (k & 63));
        return;
    }
    if (p->key->kind == EX_COLUMN && p->key->depth == 0) key = sc->wide[p->key->col];
    else if (!eval_quiet(ctx, p->key, &key)) return; /* ON / WHERE reports it */
    if (p->to_num && key.type == VT_TEXT) key = apply_affinity(ctx->arena, key, AFF_NUMERIC);
    else if (p->to_text) key = apply_affinity(ctx->arena, key, AFF_TEXT);
    if (key.type == VT_NULL && !(p->nulls && p->kind == LP_INDEX)) { /* equal to nothing */
        p->mode = LM_LIST;
        p->n = 0;
    } else if (p->kind == LP_ROWID) {
        const uint64_t at = key.type == VT_INT && t->rows.len ? (uint64_t)key.u.i - (uint64_t)t->rows.items[0]->rowid : UINT64_MAX;
        if (at < t->rows.len && t->rows.items[at]->rowid == key.u.i) { /* (rowids without gaps) */
            p->from = at;
            p->to = at + 1;
        } else if (!colidx_rowid_span(t, &key, false, &key, false, &p->from, &p->to)) {
            return;
        }
        p->mode = LM_RANGE;
    } else if (colfinder_find(&p->finder, t, colidx_key_for(t, p->col), &(KeyProbe){.eq = &key, .neq = 1}, ctx->arena, ctx->arena, &p->list, &p->n)) {
        p->mode = LM_LIST;
    } else {
        return;
    }
    sc->unsure &= ~(1ull << (k & 63));
}

/* … the last one first. */
static void turn_rows(Scan *sc, LevelPath *p) {
    if (p->n > p->room) p->sorted = arena_alloc_raw(sc->ctx->arena, sizeof *p->sorted * (p->room = p->n * 2));
    if (p->list != p->sorted) {
        for (size_t i = 0; i < p->n; i++) p->sorted[i] = p->list[p->n - 1 - i];
    } else {
        for (size_t i = 0, j = p->n - 1; i < j; i++, j--) {
            const uint32_t was = p->sorted[i];
            p->sorted[i] = p->sorted[j];
            p->sorted[j] = was;
        }
    }
    p->list = p->sorted;
}

static const uint32_t *all_rows(Arena *a, size_t n) {
    uint32_t *pos = arena_alloc_raw(a, sizeof *pos * (n + 1));
    for (size_t i = 0; i < n; i++) pos[i] = (uint32_t)i;
    return pos;
}

void access_level_start(Scan *sc, int k) {
    LevelPath *p = &sc->paths[k];
    struct LevelBounds *bounds = p->bounds;
    struct NearLevel *close = p->close;
    level_path_rows(sc, k, p);
    const TableKey *key = sc->by_key ? sc->by_key[k] : NULL;
    const bool back = sc->backs >> (k & 31) & 1;
    p->bounds = bounds; /* (level_path_rows may have taken another way) */
    p->close = close;
    p->cut = false;
    if (bounds) {
        const uint64_t bit = 1ull << (k & 63);
        if ((p->mode == LM_LIST || (!key && !back)) && level_bounds_apply(sc, k, bounds, p)) sc->loose &= ~bit;
        else sc->loose |= bit;
    }
    size_t near;
    const uint32_t *list;
    if (p->close && p->mode == LM_LIST && p->n >= NEAR_FROM && near_level_rows(sc, k, p->close, p->list, p->n, &list, &near)) {
        p->cut = p->cut || near < p->n;
        p->list = list;
        p->n = near;
    }
    if ((!key && !back) || k == (sc->ord ? sc->ord[0] : 0)) return; /* (the outermost one: scan_covering) */
    const Table *t = sc->sl->src[k].t;
    if (p->mode == LM_LIST && p->n > 1) {
        if (key) order_rows(sc, t, key, p);
    } else if (p->mode == LM_ALL || (p->mode == LM_RANGE && p->to - p->from > 1)) {
        const size_t from = p->mode == LM_ALL ? 0 : p->from, n = p->mode == LM_ALL ? t->rows.len : p->to - p->from;
        if (!p->walk) p->walk = key ? key_order(sc->ctx->arena, t, key) : all_rows(sc->ctx->arena, t->rows.len);
        if (key && p->mode == LM_RANGE) { /* (found by their rowids) */
            if (n > p->room) p->sorted = arena_alloc_raw(sc->ctx->arena, sizeof *p->sorted * (p->room = t->rows.len));
            p->n = 0;
            for (size_t i = 0; i < t->rows.len; i++) {
                p->sorted[p->n] = p->walk[i];
                p->n += p->walk[i] - (uint32_t)from < n;
            }
            p->list = p->sorted;
        } else {
            p->list = p->walk + from;
            p->n = n;
        }
        p->mode = LM_LIST;
    } else {
        return;
    }
    if (back) turn_rows(sc, p);
}

bool access_level_void(const Scan *sc, int k) {
    const LevelPath *p = &sc->paths[k];
    if (p->n || p->cut || p->mode != LM_LIST || sc->fills[k] || sc->rj || (sc->unsure >> (k & 63) & 1)) return false;
    return (p->own && !p->nown) || ((p->kind == LP_HASH || p->kind == LP_INDEX) && !p->keyed && p->key->konst);
}

uint32_t access_exact_terms(const Scan *sc, int k) {
    const LevelPath *p = &sc->paths[k];
    if ((p->kind != LP_INDEX && p->kind != LP_MATCH) || p->by || p->other) return 0;
    return (p->keyed ? keyed_level_bits(sc, p->keyed) : access_term_bit(sc, p->term)) | (p->bounds ? level_bounds_bits(sc, p->bounds) : 0);
}

const Expr *access_rowid_key(const Scan *sc, int k) {
    return sc->paths && sc->paths[k].kind == LP_ROWID ? sc->paths[k].key : NULL;
}

size_t access_level_rest(Scan *sc, int k) {
    const LevelPath *p = &sc->paths[k];
    if (p->mode != LM_LIST || ((sc->unsure | sc->loose) >> (k & 63) & 1)) return 1;
    const size_t rest = p->n - (size_t)sc->pos[k];
    sc->pos[k] = (long)p->n;
    return rest;
}

const Row *access_level_next(Scan *sc, int k) {
    const LevelPath *p = &sc->paths[k];
    const Table *t = sc->sl->src[k].t;
    size_t i = (size_t)++sc->pos[k];
    if (p->mode == LM_LIST) {
        if (i >= p->n) return NULL;
        if (i + 8 < p->n) { /* (rows are spread over memory) */
            __builtin_prefetch(&t->rows.items[p->list[i + 8]]);
            if (p->list[i + 4] < t->rows.len) __builtin_prefetch(t->rows.items[p->list[i + 4]]);
        }
        i = p->list[i];
    } else if (p->mode == LM_RANGE) {
        i += p->from;
        if (i >= p->to) return NULL;
    }
    return i < t->rows.len ? t->rows.items[i] : NULL;
}

static void describe_hash(const Scan *sc, int k, const LevelPath *p, char *buf, size_t size) {
    const Table *t = sc->sl->src[k].t;
    StrBuf sb = {0};
    for (int i = 0; i < join_hash_keys(p->hash); i++) {
        const int col = access_level_col(sc->sl, k, join_hash_own(p->hash, i));
        sb_printf(&sb, "%s%s=?", i ? " AND " : "", col < 0 ? "expression" : col == t->ncols ? "rowid" : t->cols[col].name);
    }
    snprintf(buf, size, "AUTOMATIC HASH INDEX (%s)", sb_cstr(&sb));
    sb_free(&sb);
}

void level_path_describe(const Scan *sc, int k, const LevelPath *p, char *buf, size_t size) {
    const Table *t = sc->sl->src[k].t;
    char ix[160];
    if (p->kind == LP_ROWID || (p->kind == LP_HASH && p->col == t->ncols)) snprintf(buf, size, "rowid=?");
    else if (p->kind == LP_HASH) describe_hash(sc, k, p, buf, size);
    else if (p->kind == LP_RANGE) snprintf(buf, size, "a range");
    else if (p->keyed) keyed_level_describe(sc, k, p->keyed, buf, size);
    else colidx_describe(t, p->col, ix, sizeof ix), snprintf(buf, size, "%s (%s=?)", ix, t->cols[p->col].name);
}

void access_plan_note(Scan *sc) {
    const SourceList *sl = sc->sl;
    for (int level = 0; level < sl->n; level++) {
        int k = sc->ord ? sc->ord[level] : level;
        const Source *src = &sl->src[k];
        const LevelPath *p = sc->paths ? &sc->paths[k] : NULL;
        const char *outer = sc->fills[k] && !sc->rj ? "LEFT-JOIN " : "";
        if (k == sc->cover_src) {
            char ix[160];
            colidx_describe(src->t, sc->order_col, ix, sizeof ix);
            plan_note(sc->ctx->db, "SCAN %s USING %s%s", src->name, sc->covering ? "COVERING " : "", ix);
        } else if (level == 0 && sc->outer && sc->outer->narrowed) {
            continue; /* (scan_narrow said how) */
        } else if (!p || p->kind == LP_SCAN) {
            plan_note(sc->ctx->db, "%sSCAN %s", outer, src->name);
        } else if (p->kind == LP_ROWID) {
            plan_note(sc->ctx->db, "%sSEARCH %s USING INTEGER PRIMARY KEY (rowid=?)", outer, src->name);
        } else if (p->kind == LP_RANGE) {
            range_level_note(sc, k, p->range, outer);
        } else if (p->kind == LP_SIDES) {
            sides_level_note(sc, k, p->sides, outer);
        } else if (p->kind == LP_MATCH) {
            plan_note(sc->ctx->db, "%sSEARCH %s USING FTS5 POSTINGS (MATCH)", outer, src->name);
        } else if (p->kind == LP_NEAR) {
            near_level_note(sc, k, p->near, outer);
        } else if (p->kind == LP_HASH) {
            const char *own = p->col < 0 ? "expression" : p->col == src->t->ncols ? "rowid" : src->t->cols[p->col].name;
            plan_note(sc->ctx->db, "%sSEARCH %s USING AUTOMATIC HASH INDEX (%s=?)", outer, src->name, own);
        } else if (p->keyed) {
            keyed_level_note(sc, k, p->keyed, outer);
        } else {
            char ix[160];
            colidx_describe(src->t, p->col, ix, sizeof ix);
            plan_note(sc->ctx->db, "%sSEARCH %s USING %s (%s=?)", outer, src->name, ix, src->t->cols[p->col].name);
        }
    }
}
