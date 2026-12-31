/* Joined rows of a FROM list (sources.c), one after the other: nested
 * loops. See exec_int.h. */
#include "exec_int.h"
#include "cold.h"
#include "colindex.h"
#include "labels.h"
#include "pipeline.h"
#include "rowidset.h"
#include "rows.h"

#include <string.h>

void scan_init(Scan *sc, const SourceList *sl, const FromItem *items, EvalCtx *ctx) {
    memset(sc, 0, sizeof *sc);
    sc->sl = sl;
    sc->items = items;
    sc->ctx = ctx;
    sc->order_col = -1;
    sc->cover_src = -1;
    sc->first_rows = -1;
    sc->order_by = -1;
    const Db *db = ctx->db;
    if (db && db->dry) sc->done = true; /* dry run: binding only, no rows */
    if (sl->n > 1) {
        sc->wide = arena_alloc(ctx->arena, sizeof(Value) * (size_t)(sl->width + 1));
        sc->pos = arena_alloc(ctx->arena, sizeof(long) * (size_t)sl->n);
        sc->matched = arena_alloc(ctx->arena, sizeof(bool) * (size_t)sl->n);
        sc->fills = arena_alloc(ctx->arena, sizeof(bool) * (size_t)sl->n);
        for (int k = 1; k < sl->n; k++) sc->fills[k] = items[k].join == JOIN_LEFT || items[k].join == JOIN_FULL;
        ctx->row = sc->wide;
        JoinKind last = sc->items[sl->n - 1].join;
        sc->rj = last == JOIN_RIGHT || last == JOIN_FULL;
    }
}

void scan_fill(Scan *sc, int k, const Row *r) {
    const Source *s = &sc->sl->src[k];
    Value *dst = sc->wide + s->base;
    const FillCols *few = sc->cols ? sc->cols[k] : NULL;
    if (r && few) { /* (the others stay NULL: nothing reads them) */
        for (int i = 0; i < few->n; i++) dst[few->col[i]] = r->vals[few->col[i]];
        dst[s->t->ncols] = v_int(r->rowid);
    } else if (r) {
        memcpy(dst, r->vals, sizeof(Value) * (size_t)s->t->ncols);
        dst[s->t->ncols] = v_int(r->rowid);
    } else {
        memset(dst, 0, sizeof(Value) * (size_t)(s->t->ncols + 1));
    }
}

/* Nested loops over the sources; level k's ON is checked once levels
 * 0..k are filled. A LEFT JOIN level without any match yields one row of
 * NULLs. */
/* A lateral table function's rows for the current rows of the levels
 * before it (the wide row): the new result's rows move into the
 * source's table. */
static void lateral_run(Scan *sc, int k) {
    const Source *src = &sc->sl->src[k];
    EvalCtx *ctx = sc->ctx;
    const Value *row0 = ctx->row;
    Table *t = src->t;
    if (!sc->past) sc->past = arena_alloc(ctx->arena, sizeof *sc->past * (size_t)sc->sl->n);
    if (!sc->past[k]) {
        FromItem *it = (FromItem *)src->lateral;
        if (!it->past) {
            it->past = table_function_shape(it);
            if (it->past) vec_push(&((Db *)ctx->db)->temps, it->past);
        }
        sc->past[k] = it->past;
    }
    Table *past = t->rb ? NULL : sc->past[k];
    /* the earlier rows stay until the statement ends: grouping and
     * sorting keep values that point into them */
    if (past) {
        for (size_t i = 0; i < t->rows.len; i++) rows_push(past, t->rows.items[i]);
        t->rows.len = 0;
    }
    ctx->row = sc->wide;
    bool ok = true;
    const bool again = past && table_function_again((FromItem *)src->lateral, ctx, t, &ok);
    if (again && !ok) sc->level_failed = true;
    Table *fresh = again ? NULL : table_function((FromItem *)src->lateral, ctx);
    ctx->row = row0;
    if (again) return;
    if (!fresh) {
        sc->level_failed = true;
        fresh = table_function_shape(src->lateral);
    }
    __typeof__(t->rows) keep = t->rows;
    t->rows = fresh->rows;
    fresh->rows = keep;
    table_touch(t);
    /* the earlier rows stay until the statement ends: grouping and
     * sorting keep values that point into them */
    vec_push(&((Db *)ctx->db)->temps, fresh);
}

static void level_start(Scan *sc, int k) {
    sc->pos[k] = -1;
    sc->matched[k] = false;
    if (sc->early) {
        sc->empty &= ~(1ull << (k & 63));
        if (!early_start(sc, k)) {
            sc->empty |= 1ull << (k & 63);
            return;
        }
    }
    if (sc->sl->src[k].lateral) lateral_run(sc, k);
    if (sc->paths) access_level_start(sc, k);
}

static const Row *level_next(Scan *sc, int k) {
    const Table *t = sc->sl->src[k].t;
    if (sc->outer && k == (sc->ord ? sc->ord[0] : 0)) {
        bool ok;
        return scan_next(sc->outer, &ok) ? t->rows.items[sc->outer->cur] : NULL;
    }
    if (k == sc->cover_src) { /* the outermost table in covering index order */
        size_t i = (size_t)++sc->pos[k];
        return i < sc->cover_n ? t->rows.items[sc->cover_ix[sc->rev0 ? sc->cover_n - 1 - i : i]] : NULL;
    }
    if (k == 0 && sc->semi_ix && access_level_scans(sc, 0)) { /* rows the semi-join filter listed */
        size_t i = (size_t)++sc->pos[0];
        return i < sc->semi_n ? t->rows.items[sc->semi_ix[sc->rev0 ? sc->semi_n - 1 - i : i]] : NULL;
    }
    if (sc->rev0 && k == (sc->ord ? sc->ord[0] : 0)) {
        size_t i = (size_t)++sc->pos[k];
        return i < t->rows.len ? t->rows.items[t->rows.len - 1 - i] : NULL;
    }
    if (sc->paths) return access_level_next(sc, k);
    size_t i = (size_t)++sc->pos[k];
    return i < t->rows.len ? t->rows.items[i] : NULL;
}

bool scan_join_by(Scan *sc, const Expr *e, bool desc, int64_t keep) {
    if (sc->sl->n < 2 || sc->rj || sc->started || sc->done || sc->failed) return false;
    const int k = sc->ord ? sc->ord[0] : 0;
    Table *t = sc->sl->src[k].t;
    if (sc->sl->src[k].lateral || t->stream || t->gen) return false;
    const int c = access_level_col(sc->sl, k, e);
    if (c < 0) return false;
    if (sc->cover_src >= 0) { /* (walked along an index as SQLite does: maybe this one) */
        const TableKey *w = sc->cover_src == k && !(sc->by_key && sc->by_key[k] && sc->by_key[k] != sc->walk) ? sc->walk : NULL;
        return w && w->cols[0] == c && !e->coll && !key_coll(t, w, 0) && !(w->desc && w->desc[0]) && desc == sc->rev0;
    }
    int first; /* (WITHOUT ROWID: the rows are in the order of their key) */
    const bool sorted = c == t->ncols || c == t->ipk || (!e->coll && labels_sorted(t, &first, 1) && first == c);
    if (!sorted) return keep > 0 && scan_walk_for(sc, k, e, desc, keep);
    if (!colidx_rowid_ordered(t)) return false;
    for (size_t i = 1; sc->outer && sc->outer->ix && i < sc->outer->ix_n; i++) { /* (an index's rows: of one key, they come by rowid) */
        if (sc->outer->ix[i] < sc->outer->ix[i - 1]) return false;
    }
    if (sc->outer && desc) scan_reverse(sc->outer); /* (a range of rowids, or rows by their column copies) */
    sc->rev0 = desc;
    return true;
}

/* Loops in another order: the inner joins' ONs that can be tested once
 * level L has a row, too. */
static int ons_pass(Scan *sc, int L) {
    for (int j = 1; j < sc->sl->n; j++) {
        if (sc->fills[j] || sc->on_lvl[j] != L) continue;
        const int pass = access_on_passes(sc, j);
        if (pass != 1) return pass;
    }
    return 1;
}

/* After the loops of a RIGHT / FULL JOIN: the last item's rows that
 * matched nothing, each with NULLs for the items before it. */
static bool right_unmatched(Scan *sc) {
    int n = sc->sl->n;
    const Table *t = sc->sl->src[n - 1].t;
    if (!sc->rj_phase) {
        sc->rj_phase = true;
        sc->rj_pos = 0;
    }
    while (sc->rj_pos < t->rows.len) {
        const size_t at = sc->rj_pos++;
        const Row *r = t->rows.items[sc->rj_ix ? sc->rj_ix[at] : at];
        if (sc->rj_hit && rowid_has(sc->rj_hit, r->rowid)) continue;
        for (int j = 0; j < n - 1; j++) scan_fill(sc, j, NULL);
        scan_fill(sc, n - 1, r);
        return true;
    }
    sc->rj_hit = NULL;
    return false;
}

/* A statement's working memory (its arena: sort buffers, temporary
 * tables, intermediate values) is capped, so a query over a huge join
 * fails with too_complex instead of the process running out of memory
 * (a sorted 300 x 300 x 300 self-join without LIMIT). Checked per row. */
#define STMT_MEMORY_MAX ((size_t)1536 << 20)

static bool memory_left(Scan *sc) {
    if (sc->ctx->arena->total <= STMT_MEMORY_MAX) return true;
    db_error(sc->ctx->err, "too_complex", ERR_AT_STATEMENT, "the statement needs more than %zu MB of memory", STMT_MEMORY_MAX >> 20);
    db_error_hint(sc->ctx->err, "statements are limited to %zu MB of working memory; add a LIMIT or a narrower WHERE",
                  STMT_MEMORY_MAX >> 20);
    return false;
}

static bool scan_next_join(Scan *sc, bool *ok) {
    const SourceList *sl = sc->sl;
    int n = sl->n;
    int L; /* loop level; its source is k */
    if (sc->rj_phase) return right_unmatched(sc);
    if (!sc->started) {
        sc->started = true;
        const Db *db = sc->ctx->db;
        if (db && db->plan) access_plan_note(sc);
        if (!ahead_plan(sc)) {
            *ok = false;
            return false;
        }
        L = 0;
        level_start(sc, sc->ord ? sc->ord[0] : 0);
    } else {
        L = n - 1;
    }
    const int64_t give_up = sc->ctx->db ? ((const Db *)sc->ctx->db)->give_up : 0;
    for (;;) {
        if (!(++sc->steps & 1023)) {
            const bool late = give_up && pipeline_now() > give_up;
            if (late) {
                db_error_none(sc->ctx->err);
                sc->ctx->err->set = true;
            }
            if (late || !memory_left(sc)) { /* (what the conditions make for rows that do not pass) */
                *ok = false;
                return false;
            }
        }
        int k = sc->ord ? sc->ord[L] : L;
        const Row *r = sc->empty >> (k & 63) & 1 ? NULL : level_next(sc, k);
        bool produced = false;
        if (sc->early_first && r && L == 0 && !early_row(sc, r)) continue;
        if (sc->ahead && r && L == 0) ahead_fetch(sc); /* (rows that pass: where few do, few are fetched) */
        if (r && L == 0 && sc->semi && !access_semi_pass(sc->semi, r)) continue;
        if (r) {
            scan_fill(sc, k, r);
            if (sc->now) sc->now[k] = r;
            if (sc->early_more && !early_tests(sc, L)) {
                *ok = false;
                return false;
            }
            if (sc->early && !sc->fills[k] && !early_where(sc, L, r)) continue;
            if (sc->items[k].on && (!sc->ord || sc->fills[k])) {
                const int pass = access_on_passes(sc, k);
                if (pass < 0) {
                    *ok = false;
                    return false;
                }
                if (!pass) continue;
            }
            sc->matched[k] = true; /* (a LEFT JOIN's row that another ON drops is no missing one) */
            if (sc->none_wanted >> (k & 63) & 1) {
                L--;
                continue;
            }
            produced = true;
        } else if (sc->fills[k] && !sc->matched[k]) {
            sc->matched[k] = true;
            scan_fill(sc, k, NULL);
            if (sc->now) sc->now[k] = NULL;
            produced = true;
        }
        if (produced && sc->ord) {
            const int pass = ons_pass(sc, L);
            if (pass < 0) {
                *ok = false;
                return false;
            }
            if (!pass) continue;
        }
        if (produced && (sc->early_at >> (L & 63) & 1) && !early_pass(sc, L, r)) {
            if (sc->hopeless) return false;
            continue;
        }
        if (r && produced && sc->rj && k == n - 1) { /* (a RIGHT / FULL JOIN row that matched) */
            if (!sc->rj_hit) sc->rj_hit = arena_alloc(sc->ctx->arena, sizeof *sc->rj_hit);
            rowid_add(sc->rj_hit, sc->ctx->arena, r->rowid);
        }
        if (produced) {
            if (L == n - 1) {
                sc->alike = sc->counts && r ? access_level_rest(sc, k) : 1;
                if (sc->early_more && !early_look(sc)) {
                    *ok = false;
                    return false;
                }
                return true;
            }
            L++;
            k = sc->ord ? sc->ord[L] : L;
            level_start(sc, k);
            if (sc->level_failed) {
                *ok = false;
                return false;
            }
            if (sc->paths && access_level_void(sc, k)) return false;
            continue;
        }
        if (L == 0) return sc->rj && right_unmatched(sc);
        L--;
    }
}

/* EXPLAIN QUERY PLAN: the path a one-table scan ends up with, if no
 * narrowing step noted one. */
static void plan_scan(Scan *sc) {
    const Source *src = &sc->sl->src[0];
    if (!sc->narrowed) {
        plan_note(sc->ctx->db, "SCAN %s", src->name);
    } else if (sc->order_col >= 0) {
        char ix[160];
        colidx_describe(src->t, sc->order_col, ix, sizeof ix);
        if (sc->covering) plan_note(sc->ctx->db, "SCAN %s USING COVERING %s", src->name, ix);
        else plan_note(sc->ctx->db, "SCAN %s USING %s (in ORDER BY order)", src->name, ix);
    }
}

bool scan_column(const Scan *sc, const Expr *e, RowSink *sink) {
    enum { FAR = 16, NEAR = 8 };
    const Table *t = sc->sl->n == 1 ? sc->sl->src[0].t : NULL;
    const Db *db = sc->ctx->db;
    if (!sink->room || !t || e->kind != EX_COLUMN || e->depth || !sc->ix || !sc->exact || sc->reverse || sc->done || sc->failed || scan_cc_any(sc) || sc->cc_where || t->stream || t->gen || !db || db->plan) return false;
    const size_t from = sc->next, n = sc->ix_n > from ? sc->ix_n - from : 0;
    const uint32_t *pos = sc->ix + from;
    Row *const *rows = t->rows.items;
    for (size_t i = 0; i < n; i++) {
        if (pos[i] >= t->rows.len) return false;
    }
    Value *v = sink->room(sink, n);
    for (size_t i = 0; v && i < n; i++) {
        if (i + FAR < n) __builtin_prefetch(&rows[pos[i + FAR]]);
        if (i + NEAR < n) __builtin_prefetch(rows[pos[i + NEAR]]);
        const Row *row = rows[pos[i]];
        v[i] = e->col < 0 ? v_int(row->rowid) : row->vals[e->col];
    }
    return v != NULL;
}

bool scan_next(Scan *sc, bool *ok) {
    *ok = !sc->failed;
    if (sc->done || sc->failed) return false;
    if (sc->ctx->arena->total > STMT_MEMORY_MAX && !memory_left(sc)) {
        *ok = false;
        sc->done = true;
        return false;
    }
    const SourceList *sl = sc->sl;
    if (sl->n == 0) {
        sc->done = true;
        return true;
    }
    if (sl->n == 1) {
        Table *t = sl->src[0].t;
        if (!sc->started) {
            sc->started = true;
            const Db *db = sc->ctx->db;
            if (db && db->plan) plan_scan(sc);
            if (scan_cc_any(sc) || sc->cc_where) scan_cc_start(sc, t);
        }
        size_t i = sc->next;
        if (sc->cc_on) {
            i = scan_cc_next(sc, t);
            if (i >= t->rows.len) {
                sc->done = true;
                return false;
            }
            sc->cur = i;
            const Row *r = t->rows.items[i];
            sc->ctx->row = r->vals;
            sc->ctx->rowid = r->rowid;
            return true;
        }
        if (sc->ix && !sc->reverse) {
            /* listed rows are spread over memory: fetch the list entry's
             * row pointer 16 ahead and the row block 8 ahead */
            size_t nx = sc->next;
            if (!nx && sc->ix_n > 1) { /* the first ones at once */
                size_t few = sc->ix_n < 16 ? sc->ix_n : 16;
                for (size_t x = 0; x < few; x++) __builtin_prefetch(&t->rows.items[sc->ix[x]]);
                if (few > 8) few = 8;
                for (size_t x = 0; x < few; x++) {
                    if (sc->ix[x] < t->rows.len) __builtin_prefetch(t->rows.items[sc->ix[x]]);
                }
            }
            if (nx + 16 < sc->ix_n) __builtin_prefetch(&t->rows.items[sc->ix[nx + 16]]);
            if (nx + 8 < sc->ix_n && sc->ix[nx + 8] < t->rows.len) __builtin_prefetch(t->rows.items[sc->ix[nx + 8]]);
            i = nx < sc->ix_n ? sc->ix[nx] : SIZE_MAX;
        } else if (sc->ix) i = sc->next < sc->ix_n ? sc->ix[sc->ix_n - 1 - sc->next] : SIZE_MAX;
        else if (sc->reverse) i = sc->next < sc->rev_hi - sc->rev_lo ? sc->rev_hi - 1 - sc->next : SIZE_MAX;
        else if (sc->narrowed && sc->next >= sc->end) i = SIZE_MAX;
        if (i == t->rows.len && t->gen && !sc->ix && !sc->reverse && !sc->narrowed) {
            while (i >= t->rows.len && cte_gen_more(t, ok)) { /* a recursive CTE's next rows */
            }
            if (!*ok) {
                sc->done = true;
                return false;
            }
        }
        if (i >= t->rows.len) {
            if (!t->stream || !cold_next(sc, ok)) {
                sc->done = true;
                return false;
            }
            i = sc->next = 0;
        }
        sc->next++;
        sc->cur = i;
        const Row *r = t->rows.items[i];
        sc->ctx->row = r->vals;
        sc->ctx->rowid = r->rowid;
        return true;
    }
    if (!(sc->resorts && sc->sqlite_ord ? join_resorted(sc, scan_next_join, ok) : scan_next_join(sc, ok))) {
        sc->done = true;
        return false;
    }
    sc->exact = sc->sorted || access_where_holds(sc);
    return true;
}
