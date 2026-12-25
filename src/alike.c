/* SELECT DISTINCT whose rows are different anyway (select_int.h rows_differ):
 * of any two of them, one table's rows must be different ones, and which row
 * that is shows in the result: by its rowid, by a unique key of NOT NULL
 * columns, or because it is found by such a key from what does show (orders
 * JOIN customers c ON c.id = orders.customer_id). */
#include "exec_int.h"
#include "inset.h"
#include "select_int.h"

typedef struct Alike {
    const Select *s;
    const ReadySelect *r;
    bool *known; /* per source: rows alike in the result have the same row of it */
} Alike;

/* The source that column e is of and its column there (t->ncols: the rowid); -1: none. */
static int column_at(const Alike *a, const Expr *e, int *col) {
    const SourceList *sl = a->r->sl;
    if (e->kind != EX_COLUMN || e->depth) return -1;
    const int k = sl->n == 1 ? 0 : access_src_of_col(sl, e->col);
    if (k < 0) return -1;
    const Table *t = sl->src[k].t;
    *col = sl->n == 1 && e->col < 0 ? t->ncols : e->col - sl->src[k].base;
    if (*col == t->ipk) *col = t->ncols;
    return k;
}

/* Is column col of source k in the result, texts told apart as coll does (or better)? */
static bool shows(const Alike *a, int k, int col, int coll) {
    for (int i = 0; i < a->r->ncols; i++) {
        const Expr *e = a->r->rcs[i].e;
        int c = -1;
        if (column_at(a, e, &c) == k && c == col && (!expr_collation(e) || expr_collation(e) == coll)) return true;
    }
    return false;
}

/* Has e one value in rows that are alike in the result? */
static bool fixed(const Alike *a, const Expr *e) {
    int col = -1;
    if (e->sub) return false;
    if (e->konst || e->kind == EX_LITERAL || (e->kind == EX_COLUMN && e->depth)) return true;
    const int k = column_at(a, e, &col);
    return k >= 0 && (a->known[k] || shows(a, k, col, 0));
}

/* w (an AND chain that holds in every row of the result; `only`, not -1: in
 * those with a row of this source) sets column col of source k equal to such
 * a value, under a collation that is no coarser than coll. */
static bool set_by(const Alike *a, const Expr *w, int only, int k, int col, int coll) {
    if (!w || (only >= 0 && only != k)) return false;
    if (w->kind != EX_BINARY) return false;
    if (w->op == OP_AND) return set_by(a, w->a, only, k, col, coll) || set_by(a, w->b, only, k, col, coll);
    if (w->op != OP_EQ || w->rown || (w->coll && w->coll != coll)) return false;
    const Table *t = a->r->sl->src[k].t;
    /* (text = number: '1' and '01' both equal 1) */
    const bool number = col == t->ncols || is_numeric_aff(t->cols[col].aff);
    for (int side = 0; side < 2; side++) {
        const Expr *e = side ? w->b : w->a, *x = side ? w->a : w->b;
        int c = -1;
        if (column_at(a, e, &c) != k || c != col) continue;
        if ((number || !is_numeric_aff(expr_affinity_of(x))) && fixed(a, x)) return true;
    }
    return false;
}

/* … by WHERE or an ON. */
static bool found_by(const Alike *a, int k, int col, int coll) {
    if (set_by(a, a->s->where, -1, k, col, coll)) return true;
    for (int i = 0; i < a->s->nfrom; i++) {
        if (set_by(a, a->s->from[i].on, a->s->from[i].join == JOIN_LEFT ? i : -1, k, col, coll)) return true;
    }
    return false;
}

static bool one_row(const Alike *a, int k) {
    const Table *t = a->r->sl->src[k].t;
    if (t->gen) return false;
    if (!t->norowid && (shows(a, k, t->ncols, 0) || found_by(a, k, t->ncols, 0))) return true;
    for (size_t x = 0; x < t->keys.len; x++) {
        const TableKey *key = &t->keys.items[x];
        int j = 0;
        for (; j < key->n; j++) {
            const int c = key->cols[j], coll = key_coll(t, key, j);
            if (c < 0 || !((t->cols[c].not_null && shows(a, k, c, coll)) || found_by(a, k, c, coll))) break;
        }
        if (j == key->n) return true;
    }
    return false;
}

bool reads_large(const SourceList *sl) {
    for (int k = 0; k < sl->n; k++) {
        const Table *t = sl->src[k].t;
        const Table *of = t->origin ? t->origin : t; /* (t: what stands in for one in the file) */
        if ((table_cold(of) ? of->root_rows : of->rows.len) >= LARGE_TABLE_ROWS) return true;
    }
    return false;
}

bool rows_differ(const Select *s, const ReadySelect *r) {
    const SourceList *sl = r->sl;
    enum { MOST = 64 };
    /* (tables of few rows: what DISTINCT is said to give decides which plan of
     * SQLite's the order of the rows is taken from) */
    if (r->grouped || !sl->n || sl->n != s->nfrom || sl->n > MOST || !reads_large(sl)) return false;
    for (int k = 0; k < s->nfrom; k++) {
        if (s->from[k].join == JOIN_RIGHT || s->from[k].join == JOIN_FULL || s->from[k].lateral) return false;
    }
    bool known[MOST] = {0};
    const Alike a = {s, r, known};
    int left = sl->n;
    for (bool more = true; more && left;) {
        more = false;
        for (int k = 0; k < sl->n; k++) {
            if (known[k] || !one_row(&a, k)) continue;
            known[k] = more = true;
            left--;
        }
    }
    return !left;
}
