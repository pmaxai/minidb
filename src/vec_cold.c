/* Vector search in a table whose rows are still in the file, through the
 * index stored there (ivf_file.h): reads the centroids, the member lists
 * near the query, the vectors of members that can be among the k nearest,
 * and those rows. Rows that changed since the index was stored are found
 * by the births of the table's pages and tested one by one, so the answer
 * is the one a scan of the whole table gives. */
#include "btree.h"
#include "cacheset.h"
#include "cold.h"
#include "catrec.h"
#include "codec.h"
#include "distance.h"
#include "exec_int.h"
#include "filenear.h"
#include "functions.h"
#include "ivf_file.h"
#include "pragma.h"
#include "rowmem.h"
#include "rows.h"
#include "store.h"
#include "vector.h"
#include "vecscan.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

typedef struct Hit {
    double d;
    Row *row;
} Hit;

typedef struct Search {
    Db *db;
    EvalCtx *ctx;
    const Table *t; /* in the file */
    Table *to;      /* the stand-in the query was bound to */
    const Expr *where;
    int col;
    bool l2;
    const float *q;
    uint32_t dims;
    float *x;       /* one row's vector */
    Value *vals;    /* one row's values */
    RowBulk bulk;
    VEC(Hit) hits;
    VEC(int64_t) known; /* changed rows, tested first … */
    VEC(double) kd;     /* … and the distances of those kept */
    size_t most;        /* give up when there are more hits */
    size_t none, nzero; /* changed rows without a distance; those with a vector of zeros */
    /* one lookup's result */
    int64_t rowid;
    double d;
    Row *row;
    bool found, bad;
} Search;

/* The distance of the row encoded in data; false: it has none (NULL, a
 * zero vector: *none; another size: a scan reports it). */
static bool row_distance(Search *s, const uint8_t *data, uint32_t len, double *d, bool *none) {
    Dec dec = {data, data + len, true};
    for (int c = 0; c < s->col; c++) dec_skip(&dec);
    uint32_t n = 0;
    Dec at = dec;
    const uint8_t *v = dec_vector_at(&dec, &n);
    *none = false;
    if (!v || !dec.ok) {
        *none = at.p >= at.end || dec_value(&at, s->ctx->arena).type == VT_NULL;
        s->none += *none;
        return false;
    }
    if (n != s->dims) return false;
    memcpy(s->x, v, sizeof(float) * n);
    if (!s->l2) {
        if (distance_cosine(s->x, s->q, n, d)) return true;
        *none = true;
        s->none++;
        s->nzero++;
        return false;
    }
    *d = distance_l2(s->x, s->q, n);
    return true;
}

static bool on_distance(void *ud, int64_t rowid, const uint8_t *data, uint32_t len) {
    (void)rowid;
    Search *s = ud;
    s->found = true;
    bool none;
    s->bad = !row_distance(s, data, len, &s->d, &none);
    return true;
}

/* The row encoded in data, as the executor sees rows. */
static bool on_row(void *ud, int64_t rowid, const uint8_t *data, uint32_t len) {
    Search *s = ud;
    Dec dec = {data, data + len, true};
    for (int c = 0; c < s->to->ncols; c++) s->vals[c] = stored_value(&dec, s->ctx->arena, &s->to->cols[c]);
    if (dec.ok) s->row = row_new_bulk(&s->bulk, s->to, s->vals, rowid);
    return dec.ok;
}

/* Keeps s->row at distance d if WHERE does. */
static bool keep_hit(Search *s, double d, bool *stop) {
    Row *r = s->row;
    s->row = NULL;
    bool keep = true;
    if (s->where) {
        EvalCtx *ctx = s->ctx;
        const Value *row0 = ctx->row;
        int64_t rowid0 = ctx->rowid;
        DbError *saved = ctx->err, scratch = {0};
        ctx->err = &scratch;
        ctx->row = r->vals;
        ctx->rowid = r->rowid;
        if (!eval_test(ctx, s->where, false, &keep)) *stop = true; /* (the scan reports it) */
        keep = keep && !*stop;
        ctx->err = saved;
        ctx->row = row0;
        ctx->rowid = rowid0;
    }
    if (keep) vec_push(&s->hits, ((Hit){d, r}));
    else row_unref(r);
    return keep;
}

static bool dist_of(void *ud, int64_t rowid, double *d, bool *stop) {
    Search *s = ud;
    s->rowid = rowid;
    s->found = s->bad = false;
    if (!bt_get(s->db->pager, s->t->root, rowid, on_distance, s) || s->bad) *stop = true;
    *d = s->d;
    return s->found && !*stop;
}

static bool keep_last(void *ud, double d, bool *stop) {
    Search *s = ud;
    if (!bt_get(s->db->pager, s->t->root, s->rowid, on_row, s) || !s->row) {
        *stop = true;
        return false;
    }
    const bool keep = keep_hit(s, d, stop);
    if (s->hits.len > s->most) *stop = true;
    return keep;
}

/* A row that changed since the index was stored (or lies next to one). */
static bool on_changed(void *ud, int64_t rowid, const uint8_t *data, uint32_t len) {
    Search *s = ud;
    double d;
    bool stop = false, none;
    vec_push(&s->known, rowid);
    if (!row_distance(s, data, len, &d, &none)) return none;
    if (!on_row(s, rowid, data, len)) return false;
    if (keep_hit(s, d, &stop)) vec_push(&s->kd, d);
    return !stop;
}

static int by_distance(const void *a, const void *b) {
    double x = ((const Hit *)a)->d, y = ((const Hit *)b)->d;
    return (x > y) - (x < y);
}

static int by_rowid(const void *a, const void *b) {
    int64_t x = ((const Hit *)a)->row->rowid, y = ((const Hit *)b)->row->rowid;
    return (x > y) - (x < y);
}

/* The hits within the k-th distance into the stand-in, by rowid. */
static void give(Search *s, size_t k) {
    size_t n = s->hits.len;
    if (n > 1) qsort(s->hits.items, n, sizeof(Hit), by_distance);
    if (n > k) {
        double kth = s->hits.items[k - 1].d;
        while (s->hits.items[n - 1].d > kth) n--;
    }
    if (n > 1) qsort(s->hits.items, n, sizeof(Hit), by_rowid);
    for (size_t i = 0; i < n; i++) {
        rows_push(s->to, s->hits.items[i].row);
        s->hits.items[i].row = NULL;
    }
    s->to->last_rowid = s->t->last_rowid;
    table_touch(s->to);
}

static bool cold_topk(Scan *sc, Table *t, Table *to, const Expr *where) {
    Db *db = sc->ctx->db;
    EvalCtx *ctx = sc->ctx;
    int col;
    bool l2;
    const Expr *qe;
    uint64_t seq;
    const DirEntry *e;
    const char *name, *method;
    if (sc->topk_k <= 0 || !vindex_for_topk(sc, t, &col, &l2, &qe, &seq, &e, &name, &method) || !e) return false;
    if ((uint64_t)sc->topk_k > t->root_rows / (sc->topk_within ? 32 : 64)) return false;
    Value q;
    DbError *saved = ctx->err, scratch = {0};
    ctx->err = &scratch;
    bool ok = eval_expr(ctx, qe, &q);
    if (ok && q.type == VT_TEXT) ok = vector_of_text(ctx, (Expr *)qe, q, &q, &scratch);
    ctx->err = saved;
    if (!ok || q.type != VT_VECTOR) return false;
    /* (a row looked up costs as much as five read one after the other) */
    const size_t max = sc->topk_within ? t->root_rows / 5 : store_index_age(t->root_rows), k = (size_t)sc->topk_k;
    IvfFile *f = db->ivf_file;
    if (!f || db->ivf_file_uid != e->uid) { /* (the data of a uid never changes) */
        ivf_file_free(f);
        f = db->ivf_file = ivf_file_open(db->pager, e->root, (uint64_t)e->last_rowid);
        db->ivf_file_uid = e->uid;
        if (!f) return false;
    }
    /* rows without a distance are first in the order, or last: not with
     * WHERE … IS NOT NULL, unless there are vectors of zeros */
    uint64_t nzero;
    bool refused = false;
    const uint64_t none = ivf_file_none(f, &nzero);
    without_not_null(ctx, where, col, &refused);
    if (none && !sc->topk_last && (!refused || nzero)) return false;
    /* (ivf_rank searches a file's lists as ivf_est does) */
    const bool codes = strcmp(method, "ivf_est") == 0 || strcmp(method, "ivf_rank") == 0;
    const IvfMode mode = {.miss = codes ? ivf_est_miss(vector_recall()) : 0, .share = 1};
    const bool est = mode.miss > 0 && ivf_file_has_est(f), within = sc->topk_within;
    const bool range = within && ivf_file_has_est(f); /* (its codes tell how many rows it takes, before any is read) */
    if (sc->topk_first) {
        /* (a search costs about what reading a 16th of the rows does) */
        bool most;
        if (ivf_file_within(f, db->pager, q.u.v, q.n, sc->topk_below, ctx->arena, &most) > 16 * (double)sc->topk_first) return false;
    }
    if (within && !range) {
        bool most;
        if (ivf_file_within(f, db->pager, q.u.v, q.n, sc->topk_below, ctx->arena, &most) > (double)k / 2 || most) return false;
    }
    Search s = {.db = db, .ctx = ctx, .t = t, .to = to, .where = where, .col = col, .l2 = l2, .q = q.u.v, .dims = q.n,
                .most = within ? k : SIZE_MAX};
    s.x = arena_alloc_raw(ctx->arena, sizeof(float) * ((size_t)q.n + 1));
    s.vals = arena_alloc(ctx->arena, sizeof(Value) * ((size_t)to->ncols + 1));
    IvfStats st = {0};
    IvfRowTest test = {dist_of, keep_last, &s, !where};
    ok = store_changed_rows(db, t, e->src_gen, max, on_changed, &s);
    if (within && !range) { /* (as if the k nearest were known to be that near: what is farther is not read) */
        s.kd.len = 0;
        for (size_t i = 0; i < k; i++) vec_push(&s.kd, sc->topk_below);
    }
    ok = ok &&
         (range ? ivf_file_range(f, db->pager, q.u.v, q.n, sc->topk_below, s.known.items, s.known.len, &test, t->root_rows / 10, ctx->arena, &st)
          : est ? ivf_file_est_search(f, db->pager, q.u.v, q.n, k, s.known.items, s.known.len, s.kd.items, s.kd.len, &test,
                                    max, &mode, ctx->arena, &st)
              : ivf_file_search(f, db->pager, q.u.v, q.n, k, s.known.items, s.known.len, s.kd.items, s.kd.len, &test, max,
                                ctx->arena, &st));
    row_bulk_end(&s.bulk);
    if (ok && !within && (none || s.none)) ok = sc->topk_last ? s.hits.len >= k : refused && !nzero && !s.nzero;
    if (ok) {
        give(&s, k);
        char rb[32], how[120] = "exact search";
        if (est) {
            snprintf(how, sizeof how, "approximate search: at most %.3g of the %zu nearest expected in the lists left out",
                     st.miss, k);
        }
        if (within) {
            plan_note(db, "ROWS OF %s WITHIN %g OF A VECTOR USING VECTOR INDEX %s: %zu of %zu lists, %zu rows",
                      sc->sl->src[0].name, sc->topk_below, name, st.lists_scanned, st.lists, st.rows_tested + s.known.len);
        } else plan_note(db,
                  "VECTOR TOP %lld BY %s ON %s.%s USING VECTOR INDEX %s (method %s, recall target %s; %s: "
                  "%zu of %zu lists, %zu rows)",
                  (long long)k, l2 ? "vec_distance_l2" : "vec_distance_cosine", sc->sl->src[0].name, to->cols[col].name,
                  name, method, vector_recall_text(rb, sizeof rb), how, st.lists_scanned, st.lists,
                  st.rows_tested + s.known.len);
    }
    for (size_t i = 0; i < s.hits.len; i++) {
        if (s.hits.items[i].row) row_unref(s.hits.items[i].row);
    }
    sc->rows_read = st.rows_tested + s.known.len;
    /* (the codes of all lists take a 40th of the time that reading the table into memory does) */
    if (!est && st.lists) cold_charge(t, (uint64_t)((double)t->root_rows / 40 * (double)st.lists_scanned / (double)st.lists));
    vec_free(&s.hits);
    vec_free(&s.known);
    vec_free(&s.kd);
    return ok;
}

typedef struct Sample {
    Search *s;
    size_t n, passed;
} Sample;

static bool sample_row(void *ud, int64_t rowid, const uint8_t *data, uint32_t len) {
    Sample *a = ud;
    bool stop = false;
    if (!on_row(a->s, rowid, data, len)) return false;
    const size_t had = a->s->hits.len;
    keep_hit(a->s, 0, &stop);
    a->n++;
    if (a->s->hits.len > had) row_unref(vec_pop(&a->s->hits).row), a->passed++;
    return !stop;
}

/* About which share of the rows passes s->where, as some of them say; -1: that
 * cannot be told. */
static double filter_share(Search *s) {
    enum { PLACES = 4, EACH = 32 };
    Sample a = {.s = s};
    for (uint64_t i = 0; i < PLACES; i++) {
        if (!bt_slice(s->db->pager, s->t->root, s->t->root_rows / PLACES * i + s->t->root_rows / PLACES / 2, EACH, sample_row, &a)) return -1;
    }
    return ((double)a.passed + 0.5) / (double)(a.n + 1);
}

/* The same without an index, or where it was no help: by all distances
 * (filenear.h). */
static bool scan_topk(Scan *sc, Table *t, Table *to, const Expr *where) {
    enum { LEAST = ROWS_FROM(1 << 20) /* numbers: fewer are read as soon */, KEEP = 4096 };
    Db *db = sc->ctx->db;
    EvalCtx *ctx = sc->ctx;
    const Expr *qe;
    int metric, col;
    const bool within = sc->topk_within;
    if (sc->topk_k <= 0 || !sc->topk_e || !vec_distance_term(sc->topk_e, &sc->sl->src[0], &metric, &col, &qe) || t->cols[col].vec_dims <= 0) return false;
    const size_t dims = (size_t)t->cols[col].vec_dims, k = (size_t)sc->topk_k, rows = (size_t)t->root_rows;
    if (rows * dims < LEAST || k > rows / 16) return false;
    Value q;
    DbError *saved = ctx->err, scratch = {0};
    ctx->err = &scratch;
    bool ok = eval_expr(ctx, qe, &q);
    if (ok && q.type == VT_TEXT) ok = vector_of_text(ctx, (Expr *)qe, q, &q, &scratch);
    ctx->err = saved;
    if (!ok || q.type != VT_VECTOR || q.n != dims) return false;
    Search s = {.db = db, .ctx = ctx, .t = t, .to = to, .where = where, .col = col, .l2 = metric == 1, .q = q.u.v, .dims = q.n, .most = SIZE_MAX};
    s.vals = arena_alloc(ctx->arena, sizeof(Value) * ((size_t)to->ncols + 1));
    /* (more than are wanted: a filter may drop some, a join, the next round of its search) */
    const double share = where && !within ? filter_share(&s) : 1, need = share > 0 ? 2 * (double)k / share : INFINITY;
    if (!(need < 4 * (double)k + KEEP / 2)) { /* (each costs a look into the table) */
        row_bulk_end(&s.bulk);
        vec_free(&s.hits);
        return false;
    }
    size_t most = 8 * k > KEEP ? 8 * k : KEEP;
    most = most < rows / 8 ? most : k > rows / 8 ? k : rows / 8;
    const FileNears *f = file_nears(db, t, col, metric == 1, q.u.v, q.n, within ? 0 : (size_t)need < most ? (size_t)need : most, within ? 0 : most, within ? sc->topk_below : INFINITY, within ? k : 2 * most, ctx->arena);
    bool refused = false;
    without_not_null(ctx, where, col, &refused);
    ok = f && (within || !f->none || sc->topk_last || (refused && !f->nzero));
    size_t i = 0;
    for (bool stop = false; ok && i < f->n && (within || s.hits.len < k || f->at[i].d <= s.hits.items[k - 1].d); i++) {
        if (within && f->at[i].d > sc->topk_below) break; /* (of a wider search) */
        s.rowid = f->at[i].id;
        keep_last(&s, f->at[i].d, &stop);
        ok = !stop;
    }
    row_bulk_end(&s.bulk);
    /* (fewer than k: then those without a distance follow, if WHERE lets them pass) */
    ok = ok && (within || s.hits.len >= k || (f->all && (!f->none || (refused && !f->nzero))));
    if (ok) {
        if (!db->nears->charged) cold_charge(t, rows / 3); /* (reading it into memory takes as long as four of these) */
        db->nears->charged = true;
        give(&s, within ? s.hits.len : k);
        const char *name = metric ? "vec_distance_l2" : "vec_distance_cosine", *src = sc->sl->src[0].name;
        if (within) plan_note(db, "ROWS OF %s WITHIN %g OF A VECTOR: all distances", src, sc->topk_below);
        else plan_note(db, "VECTOR TOP %zu BY %s ON %s.%s: exact distances of all rows (distance method %s), no use of an index", k, name, src, to->cols[col].name, distance_method()->name);
    }
    for (size_t h = 0; h < s.hits.len; h++) {
        if (s.hits.items[h].row) row_unref(s.hits.items[h].row);
    }
    sc->rows_read = i + 1;
    vec_free(&s.hits);
    return ok;
}

/* Is there an index for it whose data is not in the file yet? */
static bool index_to_make(Scan *sc, const Table *t) {
    int col;
    bool l2;
    const Expr *q;
    uint64_t seq;
    const DirEntry *e;
    const char *name, *method;
    return vindex_for_topk(sc, t, &col, &l2, &q, &seq, &e, &name, &method) && (!e || store_index_old(sc->ctx->db, t, e));
}

bool vindex_cold_topk(Scan *sc, Table *t, Table *to, const Expr *where) {
    const double target = vector_recall();
    if (sc->topk_exact) vector_recall_set(1);
    const bool ok = cold_topk(sc, t, to, where) || (!index_to_make(sc, t) && scan_topk(sc, t, to, where));
    vector_recall_set(target);
    if (ok && ((Db *)sc->ctx->db)->hub) cache_searched(t);
    return ok;
}
