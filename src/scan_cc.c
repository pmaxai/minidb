/* One-table scans that read WHERE's first terms from the column copies
 * (colcache.h), block by block (Scan.cc_*, exec_int.h). */
#include "colcache.h"
#include "exec_int.h"

/* filter_scan columns: a full scan of a big table whose WHERE starts
 * with `column op number` terms walks only the rows those terms do not
 * reject (found in contiguous column copies when the scan starts, after
 * the other access decisions); WHERE still runs on each row. */
enum { CC_MIN_ROWS = 2048, CC_TERMS = 8 };

void scan_cc_prepare(Scan *sc, const Table *t, const Expr *where) {
    if (!where || t->rows.len < CC_MIN_ROWS || !colcache_on()) return;
    NumTerm *nt = arena_alloc(sc->ctx->arena, sizeof(NumTerm) * CC_TERMS);
    bool all;
    int n = colcache_terms(sc->ctx, where, t, nt, CC_TERMS, true, &all);
    if (n > 0) {
        sc->cc_all = all;
        sc->cc_terms = nt;
        sc->cc_n = n;
    }
}

/* Blocks keep an early stop (LIMIT without ORDER BY) cheap. */
enum { CC_BLOCK = 4096 };

void scan_cc_start(Scan *sc, Table *t) {
    enum { FEW = 512 };
    size_t n = t->rows.len;
    if (n < CC_MIN_ROWS || n >= CC_UNDECIDED || sc->exact || sc->covering) return;
    sc->cc_lo = sc->cc_bn = sc->cc_bi = 0;
    sc->cc_end = n;
    sc->cc_step = 64;
    if (sc->ix || sc->narrowed || sc->reverse) {
        /* rows an index or a range of rowids found, or from the end on:
         * worth it for many, with copies at hand */
        sc->cc_lo = sc->next;
        sc->cc_end = sc->ix ? sc->ix_n : sc->reverse ? sc->rev_hi - sc->rev_lo : sc->end < n ? sc->end : n;
        const size_t rows = sc->cc_end > sc->cc_lo ? sc->cc_end - sc->cc_lo : 0;
        if (rows < FEW || !colcache_worth(t, sc->cc_terms, sc->cc_n, rows)) return;
    }
    sc->cc_buf = arena_alloc_raw(sc->ctx->arena, sizeof(uint32_t) * CC_BLOCK * 2);
    sc->cc_on = true;
}

/* The next block's rows into cc_buf; false: the copies cannot be read. */
static bool cc_fill(Scan *sc, Table *t) {
    size_t m, step = CC_BLOCK;
    if (sc->ix || sc->reverse) { /* (small blocks first: a LIMIT may need few) */
        step = sc->cc_step;
        if (sc->cc_step < CC_BLOCK) sc->cc_step *= 2;
    }
    const size_t hi = sc->cc_end - sc->cc_lo > step ? sc->cc_lo + step : sc->cc_end;
    if (!sc->ix && sc->reverse) {
        m = colcache_filter(t, sc->cc_terms, sc->cc_n, sc->rev_hi - hi, sc->rev_hi - sc->cc_lo, !sc->cc_all, sc->cc_buf);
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
        m = colcache_filter_at(t, sc->cc_terms, sc->cc_n, pos, hi - sc->cc_lo, !sc->cc_all, sc->cc_buf);
    } else {
        m = colcache_filter(t, sc->cc_terms, sc->cc_n, sc->cc_lo, hi, !sc->cc_all, sc->cc_buf);
    }
    if (m == (size_t)-1) return false;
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
