/* One-table scans that test WHERE's first terms block by block (Scan.cc_*,
 * exec_int.h): numbers and short texts in the column copies (colcache.h),
 * then comparisons of expressions over them (colexpr.h), then `column LIKE
 * '%text%'` (GLOB, instr()) on the rows that are left, which are fetched ahead. */
#include "colcache.h"
#include "colcache_int.h"
#include "colexpr.h"
#include "exec_int.h"
#include "functions.h"
#include "narrow_int.h"
#include "textutil.h"

#include <string.h>

/* filter_scan columns: a full scan of a big table whose WHERE starts
 * with `column op number` terms walks only the rows those terms do not
 * reject (found in contiguous column copies when the scan starts, after
 * the other access decisions); WHERE still runs on each row. */
enum { CC_MIN_ROWS = ROWS_FROM(2048), CC_TERMS = 8 };

typedef struct LikeTerm {
    int col;
    bool negated;
    LikePlain p;
} LikeTerm;

/* `instr(column, text)` as a condition: itself, > 0, <> 0, >= 1 or = 0
 * (*no); its call, or NULL. */
static const Expr *instr_term(const Expr *w, bool *no) {
    *no = false;
    if (w->kind == EX_BINARY && w->b->kind == EX_LITERAL && w->b->lit.type == VT_INT) {
        const int64_t k = w->b->lit.u.i;
        *no = w->op == OP_EQ;
        if (!(k == 0 && (w->op == OP_GT || w->op == OP_NE || *no)) && !(k == 1 && w->op == OP_GE)) return NULL;
        w = w->a;
    }
    return w->kind == EX_FUNC && w->fdef && w->nargs == 2 && strcmp(w->fdef->name, "instr") == 0 ? w : NULL;
}

/* w as such a term. */
static bool like_term(EvalCtx *ctx, const Expr *w, const Table *t, LikeTerm *x) {
    bool no;
    const Expr *in = instr_term(w, &no);
    if (!in && (w->kind != EX_LIKE || w->c)) return false;
    const Expr *col = in ? in->args[0] : w->a, *text = in ? in->args[1] : w->b;
    if (col->kind != EX_COLUMN || col->depth || col->col < 0 || col->col >= t->ncols || !expr_fixed(text)) return false;
    Value v;
    const bool ok = eval_quiet(ctx, text, &v);
    *x = (LikeTerm){.col = col->col, .negated = in ? no : w->negated};
    if (!ok || v.type != VT_TEXT) return false;
    if (!in) return w->glob ? glob_plain(v.u.s, v.n, &x->p) : like_plain(v.u.s, v.n, &x->p);
    x->p = (LikePlain){.m = v.u.s, .k = v.n, .lead = true, .trail = true, .exact = true};
    return true;
}

/* Fewer rows than this found by an index or a range of rowids are tested as
 * they are. */
enum { CC_FEW = ROWS_FROM(512) };

static void prepare(Scan *sc, const Table *t, const Expr *where, size_t rows);

void scan_cc_prepare(Scan *sc, const Table *t, const Expr *where) { prepare(sc, t, where, 0); }

void scan_cc_now(Scan *sc, const Table *t) {
    const Expr *where = sc->cc_where;
    if (!where) return;
    const size_t rows = sc->ix ? sc->ix_n : sc->reverse ? sc->rev_hi - sc->rev_lo : sc->narrowed && sc->end < t->rows.len ? sc->end - sc->next : t->rows.len;
    prepare(sc, t, where, sc->may_stop ? rows / 4 + 1 : rows);
    sc->cc_where = NULL;
}

/* rows: how many the scan is to test, 0 as long as that is open. */
static void prepare(Scan *sc, const Table *t, const Expr *where, size_t rows) {
    const bool known = rows > 0;
    if (!where || t->rows.len < CC_MIN_ROWS || !colcache_on()) return;
    if (sc->ix ? sc->ix_n < CC_FEW : sc->narrowed && !sc->reverse && sc->end < sc->next + CC_FEW) return;
    if (sc->first_rows >= 0) { /* (a few rows may be all: no list of a whole table's values for them) */
        const Expr *w[AND_TERMS];
        const int m = narrow_terms(where, w, 0);
        for (int i = 0; i < m; i++) {
            if (w[i]->kind == EX_IN && w[i]->sub && in_wants_index(sc->ctx, w[i], 0)) return;
        }
    }
    NumTerm *nt = arena_alloc(sc->ctx->arena, sizeof(NumTerm) * CC_TERMS);
    bool all;
    const Expr *w[AND_TERMS];
    const int m = narrow_terms(where, w, 0);
    if (m == AND_TERMS) return; /* (there may be more) */
    uint64_t done;
    const int n = colcache_terms_of(sc->ctx, w, m, t, &rows, nt, CC_TERMS, &done);
    all = n == m;
    LikeTerm *like = NULL;
    const ColExpr **expr = NULL;
    int nlike = 0, nexpr = 0;
    if (!all && !known) sc->cc_where = where;
    if (!all) {
        const bool whole = !sc->ix && !sc->narrowed && !sc->reverse && !sc->may_stop;
        like = arena_alloc(sc->ctx->arena, sizeof *like * AND_TERMS);
        expr = arena_alloc(sc->ctx->arena, sizeof *expr * AND_TERMS);
        for (int i = 0; i < m; i++) {
            if (done >> i & 1) continue;
            if (like_term(sc->ctx, w[i], t, &like[nlike])) nlike++;
            else if (whole && (expr[nexpr] = colexpr_of(sc->ctx, w[i], (Table *)t, rows)) != NULL && !(expr[nexpr]->ndist && (n || nlike || sc->first_rows >= 0))) nexpr++; /* (distances: only if all rows need them) */
        }
        all = n + nlike + nexpr == m;
    }
    if (n + nlike + nexpr == 0) return;
    sc->cc_all = all;
    sc->cc_terms = nt;
    sc->cc_n = n;
    sc->cc_likes = like;
    sc->cc_nlike = nlike;
    sc->cc_exprs = expr;
    sc->cc_nexpr = nexpr;
}

/* The rows of pos[0..m) that term x lets through (CC_UNDECIDED: WHERE has to
 * tell, for a value that is no text). */
static size_t pass_like(const Table *t, const LikeTerm *x, uint32_t *pos, size_t m) {
    enum { FAR = 24, NEAR = 10 };
    Row *const *rows = t->rows.items;
    size_t o = 0;
    for (size_t i = 0; i < m; i++) {
        if (i + FAR < m) __builtin_prefetch(&rows[pos[i + FAR] & ~CC_UNDECIDED]->vals[x->col]);
        if (i + NEAR < m) {
            const Value *next = &rows[pos[i + NEAR] & ~CC_UNDECIDED]->vals[x->col];
            if (next->type == VT_TEXT) __builtin_prefetch(next->u.s);
        }
        const uint32_t p = pos[i];
        const Value *v = &rows[p & ~CC_UNDECIDED]->vals[x->col];
        if (v->type == VT_TEXT) {
            if (like_plain_match(&x->p, v->u.s, v->n) != x->negated) pos[o++] = p;
        } else if (v->type != VT_NULL) {
            pos[o++] = p | CC_UNDECIDED;
        }
    }
    return o;
}

/* The conditions of the expressions, opened; without them (they cannot be
 * had) WHERE tests the rows. */
static void open_exprs(Scan *sc, Table *t) {
    sc->cc_conds = arena_alloc(sc->ctx->arena, sizeof(ColCond *) * (size_t)(sc->cc_nexpr + 1));
    for (int i = 0; i < sc->cc_nexpr; i++) {
        sc->cc_conds[i] = colexpr_cond(sc->ctx, sc->cc_exprs[i], t);
        if (sc->cc_conds[i]) continue;
        sc->cc_nexpr = 0;
        sc->cc_all = false;
    }
}

/* Those of the rows pos[0..m) of one block that the terms behind the NumTerms let
 * through; SIZE_MAX: not to be said. */
static size_t pass_others(Scan *sc, const Table *t, uint32_t *pos, size_t m) {
    for (int i = 0; i < sc->cc_nexpr && m != SIZE_MAX; i++) m = colexpr_pass(sc->cc_conds[i], pos, m);
    for (int i = 0; i < sc->cc_nlike && m != SIZE_MAX; i++) m = pass_like(t, &sc->cc_likes[i], pos, m);
    return m;
}

/* Blocks keep an early stop (LIMIT without ORDER BY) cheap. */
enum { CC_BLOCK = 4096 };

void scan_cc_start(Scan *sc, Table *t) {
    size_t n = t->rows.len;
    if (n < CC_MIN_ROWS || n >= CC_UNDECIDED || sc->exact || sc->covering) return;
    scan_cc_now(sc, t);
    if (sc->cc_nexpr && (sc->ix || sc->narrowed || sc->reverse || sc->may_stop)) sc->cc_nexpr = 0, sc->cc_all = false; /* (a scan of all rows then) */
    if (sc->cc_nexpr) open_exprs(sc, t);
    if (!scan_cc_any(sc)) return;
    sc->cc_lo = sc->cc_bn = sc->cc_bi = 0;
    sc->cc_end = n;
    sc->cc_step = 64;
    if (sc->ix || sc->narrowed || sc->reverse) {
        /* rows an index or a range of rowids found, or from the end on:
         * worth it for many, with copies at hand */
        sc->cc_lo = sc->next;
        sc->cc_end = sc->ix ? sc->ix_n : sc->reverse ? sc->rev_hi - sc->rev_lo : sc->end < n ? sc->end : n;
        const size_t rows = sc->cc_end > sc->cc_lo ? sc->cc_end - sc->cc_lo : 0;
        if (rows < CC_FEW || !colcache_worth(t, sc->cc_terms, sc->cc_n, rows)) return;
    } else {
        sc->cc_later = sc->may_stop && sc->cc_n;
    }
    sc->cc_buf = arena_alloc_raw(sc->ctx->arena, sizeof(uint32_t) * CC_BLOCK * 2);
    sc->cc_on = true;
}

/* The rows lo … hi - 1 that the terms on copies let through into cc_buf (all,
 * undecided, while making the copies would take longer than testing them). */
static size_t in_copies(Scan *sc, Table *t, size_t lo, size_t hi) {
    sc->cc_later = sc->cc_later && !colcache_worth(t, sc->cc_terms, sc->cc_n, hi - lo);
    if (sc->cc_later) {
        for (size_t i = lo; i < hi; i++) sc->cc_buf[i - lo] = (uint32_t)i | CC_UNDECIDED;
        return hi - lo;
    }
    if (sc->cc_n) return colcache_filter(t, sc->cc_terms, sc->cc_n, lo, hi, !sc->cc_all, sc->cc_buf);
    for (size_t i = lo; i < hi; i++) sc->cc_buf[i - lo] = (uint32_t)i;
    return hi - lo;
}

/* The next block's rows into cc_buf; false: the copies cannot be read. */
static bool cc_fill(Scan *sc, Table *t) {
    size_t m, step = CC_BLOCK;
    if (sc->ix || sc->reverse || sc->cc_later) { /* (small blocks first: a LIMIT may need few) */
        step = sc->cc_step;
        if (sc->cc_step < CC_BLOCK) sc->cc_step *= 2;
    }
    const size_t hi = sc->cc_end - sc->cc_lo > step ? sc->cc_lo + step : sc->cc_end;
    if (!sc->ix && sc->reverse) {
        m = in_copies(sc, t, sc->rev_hi - hi, sc->rev_hi - sc->cc_lo);
        for (size_t i = 0; m != (size_t)-1 && i < m / 2; i++) {
            const uint32_t x = sc->cc_buf[i];
            sc->cc_buf[i] = sc->cc_buf[m - 1 - i];
            sc->cc_buf[m - 1 - i] = x;
        }
    } else if (sc->ix) {
        const uint32_t *pos = sc->ix + sc->cc_lo;
        if (sc->reverse) {
            uint32_t *back = sc->cc_buf + CC_BLOCK;
            for (size_t i = sc->cc_lo; i < hi; i++) back[i - sc->cc_lo] = sc->ix[sc->ix_n - 1 - i];
            pos = back;
        }
        m = hi - sc->cc_lo;
        if (sc->cc_n) m = colcache_filter_at(t, sc->cc_terms, sc->cc_n, pos, m, !sc->cc_all, sc->cc_buf);
        else memcpy(sc->cc_buf, pos, sizeof *pos * m);
    } else {
        m = in_copies(sc, t, sc->cc_lo, hi);
    }
    if (m == (size_t)-1) return false;
    m = pass_others(sc, t, sc->cc_buf, m);
    if (m == SIZE_MAX) return false;
    sc->cc_lo = hi;
    sc->cc_bn = m;
    sc->cc_bi = 0;
    return true;
}

/* The next row position of a cc scan, or SIZE_MAX at the end (or when
 * the copies cannot be read: then the rest is scanned row by row). */
size_t scan_cc_next(Scan *sc, Table *t) {
    while (sc->cc_bi >= sc->cc_bn) {
        if (sc->cc_lo >= sc->cc_end) return SIZE_MAX;
        if (!cc_fill(sc, t)) {
            sc->cc_on = sc->exact = false;
            sc->next = sc->cc_lo + 1;
            if (!sc->ix) return sc->reverse ? sc->rev_hi - 1 - sc->cc_lo : sc->cc_lo;
            return sc->ix[sc->reverse ? sc->ix_n - 1 - sc->cc_lo : sc->cc_lo];
        }
    }
    if (sc->cc_bi + 16 < sc->cc_bn) { /* (rows are spread over memory) */
        __builtin_prefetch(&t->rows.items[sc->cc_buf[sc->cc_bi + 16] & ~CC_UNDECIDED]);
        __builtin_prefetch(t->rows.items[sc->cc_buf[sc->cc_bi + 8] & ~CC_UNDECIDED]);
    }
    const uint32_t p = sc->cc_buf[sc->cc_bi++];
    sc->exact = sc->cc_all && !(p & CC_UNDECIDED); /* (decided by the copies: WHERE need not run) */
    return p & ~CC_UNDECIDED;
}

bool scan_cc_list(Scan *sc, Table *t, Expr *where, uint32_t **pos, size_t *m) {
    const size_t n = t->rows.len;
    if (!sc->ix && !sc->narrowed) scan_cc_now(sc, t);
    if (!scan_cc_any(sc) || !sc->cc_all || sc->ix || sc->narrowed || n >= CC_UNDECIDED) return false;
    if (sc->cc_nexpr) open_exprs(sc, t);
    if (!sc->cc_all) return false;
    uint32_t *p = arena_alloc_raw(sc->ctx->arena, sizeof *p * (n + 1));
    size_t o = 0;
    if (!sc->cc_nexpr && !sc->cc_nlike) {
        o = colcache_filter(t, sc->cc_terms, sc->cc_n, 0, n, false, p);
        if (o == (size_t)-1) return false;
    }
    for (size_t lo = 0; lo < n && (sc->cc_nexpr || sc->cc_nlike); lo += CC_B) {
        const size_t hi = n - lo > CC_B ? lo + CC_B : n;
        size_t k = hi - lo;
        if (sc->cc_n) k = colcache_filter(t, sc->cc_terms, sc->cc_n, lo, hi, false, p + o);
        else for (size_t i = lo; i < hi; i++) p[o + i - lo] = (uint32_t)i;
        if (k == (size_t)-1 || (k = pass_others(sc, t, p + o, k)) == SIZE_MAX) return false;
        o += k;
    }
    *pos = p;
    *m = o;
    return colcache_settle(sc->ctx, where, t, p, m);
}
