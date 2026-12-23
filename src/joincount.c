/* Joins whose last level is only counted: SELECT c.name, count(o.id) FROM c
 * LEFT JOIN o ON o.cust = c.id GROUP BY c.id reads nothing of o but its
 * index, so the rows an index lookup finds are taken at once: scan_next
 * gives the first of them and how many there are (Scan.alike). */
#include "aggregate.h"
#include "exec_int.h"

/* Does e read source k outside its aggregate calls? */
static bool reads_plain(const SourceList *sl, int k, const Expr *e) {
    if (!e || e->agg) return false;
    if (e->kind == EX_COLUMN || e->sub || e->win) return access_reads(sl, e) >> k & 1;
    if (reads_plain(sl, k, e->a) || reads_plain(sl, k, e->b) || reads_plain(sl, k, e->c)) return true;
    for (int i = 0; i < e->nargs; i++) {
        if (reads_plain(sl, k, e->args[i])) return true;
    }
    return false;
}

bool scan_counts(Scan *sc, const Select *s, const ResultCol *rcs, int ncols, const int *ref, Expr *const *calls, const AggKind *kinds, int nagg) {
    const SourceList *sl = sc->sl;
    const int n = sl->n;
    if (n < 2 || n > 32 || sc->rj || sc->done || sc->failed || !sc->paths || s->from != sc->items) return false;
    const int k = sc->ord ? sc->ord[n - 1] : n - 1;
    const Table *t = sl->src[k].t;
    const Expr *term = access_exact_term(sc, k);
    if (!term || !access_only_term(sc, k, term)) return false;
    for (int i = 0; i < nagg; i++) {
        const Expr *c = calls[i];
        if (kinds[i] == AGG_COUNT_STAR) continue;
        if (c->nagg_order || (!c->distinct && kinds[i] != AGG_COUNT && kinds[i] != AGG_MIN && kinds[i] != AGG_MAX)) return false;
        const int col = kinds[i] == AGG_COUNT && !c->distinct && c->nargs == 1 ? access_level_col(sl, k, c->args[0]) : -1;
        if (col >= 0 && (col == t->ncols || col == t->ipk || t->cols[col].not_null)) continue; /* (never NULL in a row found) */
        for (int j = 0; j < c->nargs; j++) {
            if (access_reads(sl, c->args[j]) >> k & 1) return false;
        }
    }
    if (reads_plain(sl, k, s->having)) return false;
    for (int i = 0; i < ncols; i++) {
        if (reads_plain(sl, k, rcs[i].e)) return false;
    }
    for (int i = 0; i < s->ngroup; i++) {
        if (access_reads(sl, s->group[i]) >> k & 1) return false;
    }
    for (int i = 0; i < s->norder; i++) {
        if (ref[i] < 0 && reads_plain(sl, k, s->order[i].e)) return false;
    }
    sc->counts = true;
    return true;
}
