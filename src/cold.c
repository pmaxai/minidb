#include "cold.h"

#include "aggregate.h"
#include "bigmem.h"
#include "btree.h"
#include "catrec.h"
#include "codec.h"
#include "colidx_file.h"
#include "colindex.h"
#include "rowmem.h"
#include "rows.h"
#include "store.h"

#include <string.h>

/* Smaller tables are read at once (a covering index's row order also
 * counts for those: select.c scan_covering). */
enum { COLD_MIN = LARGE_TABLE_ROWS, KEEP = 8, MANY = 64 };

struct ColdTable {
    Table *t;     /* the stand-in */
    uint64_t uid; /* whose */
    bool busy;    /* in use by the running statement */
};

bool cold_charge(Table *t, uint64_t rows) {
    uint64_t sum = __atomic_add_fetch(&t->cold_work, rows, __ATOMIC_RELAXED);
    return sum <= t->root_rows + 1024;
}

/* What finding one row costs, in rows read one after the other while the
 * whole table is read: about 2 µs against 0.1 µs and 0.7 ns a byte. */
static uint64_t descent(Db *db, const Table *t) {
    uint64_t bytes = 0;
    bt_row_bytes(db->pager, t->root, &bytes);
    return 1 + 2000 / (100 + bytes * 7 / 10);
}

Table *cold_source(Db *db, Table *t) {
    if (!db->pager || !__atomic_load_n(&t->cold, __ATOMIC_RELAXED) || t->root_rows < COLD_MIN || t->fts || t->view_sql) {
        return NULL;
    }
    struct ColdTable *c = NULL;
    for (size_t i = 0; i < db->colds.len && !c; i++) {
        struct ColdTable *x = &db->colds.items[i];
        if (!x->busy && x->uid == t->uid && x->t->def_hash == t->def_hash) c = x;
    }
    if (!c && db->colds.len >= MANY) return NULL; /* (a subquery run for each row: read the table) */
    if (!c) {
        for (size_t i = 0; i < db->colds.len && !c && db->colds.len >= KEEP; i++) {
            if (!db->colds.items[i].busy) c = &db->colds.items[i];
        }
        if (c) {
            table_free(c->t);
        } else {
            vec_push(&db->colds, ((struct ColdTable){0}));
            c = &db->colds.items[db->colds.len - 1];
        }
        c->uid = t->uid;
        c->t = table_shell(t);
        c->t->uid = c->t->root = 0; /* a table of its own, with nothing to read from the file */
        c->t->root_gen = 0;
        c->t->cold = false;
    }
    c->busy = true;
    c->t->origin = t;
    return c->t;
}

typedef struct Fill {
    Table *to;
    Arena a;
    Value *vals;
    RowBulk bulk;
} Fill;

static bool fill_row(void *ud, int64_t rowid, const uint8_t *data, uint32_t len) {
    Fill *f = ud;
    Dec d = {data, data + len, true};
    for (int c = 0; c < f->to->ncols; c++) {
        if (d.p < d.end) f->vals[c] = dec_value(&d, &f->a);
        else memset(&f->vals[c], 0, sizeof(Value)); /* NULL */
    }
    if (d.ok) rows_push(f->to, row_new_bulk(&f->bulk, f->to, f->vals, rowid));
    arena_reset(&f->a);
    return d.ok;
}

/* The rows a query needs, as positions [from, from + n) in t's tree
 * or as rowids. */
typedef struct Need {
    uint64_t from, n;
    const int64_t *ids;
    int nids;
    bool ends; /* the first and the last row */
    int col;   /* >= 0: an index on this column could tell, but the file has none */
} Need;

static bool read_need(Db *db, const Table *t, Table *to, const Need *need) {
    Fill f = {.to = to};
    arena_init(&f.a, 16 * 1024);
    f.vals = xcalloc((size_t)to->ncols + 1, sizeof(Value));
    bool ok = true;
    if (need->ids) {
        for (int i = 0; i < need->nids && ok; i++) ok = bt_get(db->pager, t->root, need->ids[i], fill_row, &f);
    } else if (need->ends) {
        ok = bt_slice(db->pager, t->root, 0, 1, fill_row, &f) &&
             bt_slice(db->pager, t->root, t->root_rows - 1, 1, fill_row, &f);
    } else {
        ok = bt_slice(db->pager, t->root, need->from, need->n, fill_row, &f);
    }
    row_bulk_end(&f.bulk);
    to->cold_work = 1; /* filled */
    table_touch(to);
    to->last_rowid = t->last_rowid;
    free(f.vals);
    arena_free(&f.a);
    return ok;
}

/* ---- column indexes in the file (colidx_file.h) ---- */

static int cmp_id(const void *a, const void *b) {
    int64_t x = *(const int64_t *)a, y = *(const int64_t *)b;
    return (x > y) - (x < y);
}

static int unique_ids(int64_t *ids, size_t n) {
    if (n > 1) qsort(ids, n, sizeof *ids, cmp_id);
    size_t o = 0;
    for (size_t i = 0; i < n; i++) {
        if (!o || ids[i] != ids[o - 1]) ids[o++] = ids[i];
    }
    return (int)o;
}

/* The index of column col of t in the file, *made the generation it
 * describes; false: there is none (*missing) or it is damaged. */
static bool open_index(Db *db, const Table *t, int col, ColIdxFile *f, uint64_t *made, bool *missing) {
    const TableKey *k = colidx_of(t, col);
    const DirEntry *e = k ? store_index(db, t, k->seq) : NULL;
    *missing = k && !e;
    if (!e) return false;
    *made = e->src_gen;
    return colidx_file_open(f, db->pager, e->root, (uint64_t)e->last_rowid, col);
}

/* Rows changed since the index was stored: those in ranges (all, if
 * ranges is NULL). */
typedef struct Later {
    int col;
    const KeyRange *ranges;
    int n;
    Arena a;
    VEC(int64_t) ids;
} Later;

static bool later_row(void *ud, int64_t rowid, const uint8_t *data, uint32_t len) {
    Later *l = ud;
    if (l->ranges) {
        Dec d = {data, data + len, true};
        for (int c = 0; c < l->col && d.p < d.end; c++) dec_skip(&d);
        Value v = d.p < d.end ? dec_value(&d, &l->a) : v_null();
        uint64_t p = colidx_prefix(v);
        arena_reset(&l->a);
        if (!d.ok) return false;
        int i = 0;
        while (i < l->n && (p < l->ranges[i].lo || p > l->ranges[i].hi)) i++;
        if (i == l->n) return true;
    }
    vec_push(&l->ids, rowid);
    return true;
}

/* The rows whose value in col lies in one of the ranges (and perhaps a
 * few others) by the index in the file; false: no index, or too many. */
static bool index_rows(Scan *sc, const Table *t, int col, const KeyRange *r, int n, Need *need, bool *missing) {
    Db *db = sc->ctx->db;
    ColIdxFile f;
    uint64_t made, total = 0, most = t->root_rows / 8 / descent(db, t) + 100;
    if (!open_index(db, t, col, &f, &made, missing)) return false;
    uint64_t *from = arena_alloc_raw(sc->ctx->arena, sizeof *from * 2 * ((size_t)n + 1));
    for (int i = 0; i < n; i++) {
        if (!colidx_file_rank(&f, r[i].lo, false, &from[2 * i]) || !colidx_file_rank(&f, r[i].hi, true, &from[2 * i + 1])) {
            return false;
        }
        total += from[2 * i + 1] - from[2 * i];
        if (total > most) return false;
    }
    Later l = {.col = col, .ranges = r, .n = n};
    arena_init(&l.a, 4096);
    bool ok = store_changed_rows(db, t, made, (size_t)t->root_rows / 16 + 1000, later_row, &l) && l.ids.len <= most;
    if (ok) {
        int64_t *ids = arena_alloc_raw(sc->ctx->arena, sizeof *ids * ((size_t)total + l.ids.len + 1));
        size_t m = l.ids.len;
        if (m) memcpy(ids, l.ids.items, sizeof *ids * m);
        for (int i = 0; i < n && ok; i++) {
            size_t k = (size_t)(from[2 * i + 1] - from[2 * i]);
            ok = colidx_file_read(&f, from[2 * i], k, NULL, ids + m);
            m += k;
        }
        need->nids = unique_ids(ids, m);
        need->ids = ids;
    }
    vec_free(&l.ids);
    arena_free(&l.a);
    return ok;
}

static bool in_ids(const int64_t *v, size_t n, int64_t x) {
    size_t lo = 0, hi = n;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (v[mid] < x) lo = mid + 1;
        else hi = mid;
    }
    return lo < n && v[lo] == x;
}

static bool seen_row(void *ud, int64_t rowid, const uint8_t *data, uint32_t len) {
    (void)rowid, (void)data, (void)len;
    *(bool *)ud = true;
    return true;
}

/* The first (last) k rows in the order of an indexed column, with all that
 * share the last one's prefix, and every row changed since the index was
 * stored. */
static bool first_by_index(Scan *sc, const Table *t, Need *need, bool *missing) {
    enum { BATCH = 64 };
    Db *db = sc->ctx->db;
    ColIdxFile f;
    uint64_t made, k = (uint64_t)sc->first_rows, most = t->root_rows / 8 / descent(db, t) + 100;
    if (!open_index(db, t, sc->order_by, &f, &made, missing) || k > most) return false;
    Later l = {.col = sc->order_by};
    arena_init(&l.a, 4096);
    bool ok = store_changed_rows(db, t, made, (size_t)most, later_row, &l);
    VEC(int64_t) ids = {0};
    uint64_t pfx[BATCH], last = 0, got = 0;
    int64_t rid[BATCH];
    bool more = k > 0;
    for (uint64_t at = 0; ok && more && at < f.n;) {
        size_t n = f.n - at < BATCH ? (size_t)(f.n - at) : BATCH;
        uint64_t from = sc->last_rows ? f.n - at - n : at;
        ok = colidx_file_read(&f, from, n, pfx, rid);
        for (size_t j = 0; j < n && ok && more; j++) {
            size_t i = sc->last_rows ? n - 1 - j : j;
            if (got >= k && pfx[i] != last) {
                more = false;
                break;
            }
            last = pfx[i];
            if (l.ids.len && in_ids(l.ids.items, l.ids.len, rid[i])) continue;
            bool there = false; /* (it may have been deleted) */
            ok = bt_get(db->pager, t->root, rid[i], seen_row, &there) && ids.len < most * 2;
            if (!there) continue;
            vec_push(&ids, rid[i]);
            got++;
        }
        at += n;
    }
    if (ok) {
        int64_t *all = arena_alloc_raw(sc->ctx->arena, sizeof *all * (ids.len + l.ids.len + 1));
        if (ids.len) memcpy(all, ids.items, sizeof *all * ids.len);
        if (l.ids.len) memcpy(all + ids.len, l.ids.items, sizeof *all * l.ids.len);
        need->nids = unique_ids(all, ids.len + l.ids.len);
        need->ids = all;
    }
    vec_free(&ids);
    vec_free(&l.ids);
    arena_free(&l.a);
    return ok;
}

/* Which rows of the one source's table t can matter; false: not known, or
 * too many. */
static bool find_need(Scan *sc, const Table *t, const Expr *where, Need *need, bool *ok) {
    Db *db = sc->ctx->db;
    memset(need, 0, sizeof *need);
    need->col = -1;
    if (!where) {
        need->ends = sc->end_rows;
        if (need->ends) return true;
        if (sc->first_rows < 0) return false;
        if (sc->order_by >= 0) {
            bool missing;
            if (first_by_index(sc, t, need, &missing)) return true;
            if (missing) need->col = sc->order_by;
            return false;
        }
        need->n = (uint64_t)sc->first_rows < t->root_rows ? (uint64_t)sc->first_rows : t->root_rows;
        need->from = sc->last_rows ? t->root_rows - need->n : 0;
        return true;
    }
    if (scan_rowid_list(sc, sc->sl->src[0].t, where, &need->ids, &need->nids)) return true;
    int64_t lo, hi;
    if (!scan_rowid_bounds(sc, sc->sl->src[0].t, where, &lo, &hi)) {
        const KeyRange *r;
        int col, n;
        bool missing;
        if (!scan_index_need(sc, sc->sl->src[0].t, where, &col, &r, &n)) return false;
        if (index_rows(sc, t, col, r, n, need, &missing)) return true;
        if (missing) need->col = col;
        return false;
    }
    if (lo > hi) return true;
    uint64_t end;
    *ok = bt_rank(db->pager, t->root, lo, false, &need->from) && bt_rank(db->pager, t->root, hi, true, &end);
    need->n = *ok && end > need->from ? end - need->from : 0;
    return true;
}

/* ---- streams ----
 *
 * One scan over a whole table (or a large part of it) that nobody else
 * wants yet: its rows pass through the stand-in in blocks, without being
 * kept. Texts and blobs are used where they lie in the mapped file (its
 * pages stay as they are while the statement runs); values that must be
 * copied (vectors, for their alignment, and values in page chains) stay
 * until the statement ends only where the query may keep them, and
 * columns it does not read are not decoded. */

enum { BLOCK = 1024, PAY_CHUNK = 2 << 20 };
enum { COL_UNUSED = 0, COL_READ = 1, COL_KEPT = 2 };

typedef struct PayChunk {
    struct PayChunk *next;
    size_t n;
} PayChunk;

struct ColdStream {
    Table *t;            /* the table in the file */
    uint64_t next, end;  /* rows still to come */
    uint8_t *use;        /* per column COL_… */
    char *rows;          /* the block's rows */
    size_t row_size;
    size_t n;
    Arena block;         /* copied values of this block */
    PayChunk *pay;       /* … of the statement (bigmem.h) */
    size_t at;
    bool damaged;
};

/* Functions that never return (part of) an argument. */
static bool returns_new(const char *name) {
    static const char *const names[] = {"length", "vec_distance_cosine", "vec_distance_l2", "vec_dims", "vec_norm", "abs",
                                        "round", "typeof", "instr", "unicode", "octet_length", "hex", "embed"};
    for (size_t i = 0; i < sizeof names / sizeof *names; i++) {
        if (ascii_casecmp_n(name, strlen(name), names[i], strlen(names[i])) == 0) return true;
    }
    return false;
}

/* How e uses the columns of the one source (keep: its value may be
 * kept). */
static void mark_use(const Expr *e, uint8_t *use, int ncols, bool keep) {
    if (!e || e->konst) return;
    if (e->kind == EX_COLUMN) {
        uint8_t u = keep ? COL_KEPT : COL_READ;
        if (e->depth == 0 && e->col >= 0 && e->col < ncols && use[e->col] < u) use[e->col] = u;
        return;
    }
    if (e->sub || e->win || e->kind == EX_STAR || e->kind == EX_MATCH || e->kind == EX_FTS_AUX) {
        memset(use, COL_KEPT, (size_t)ncols); /* (a subquery's columns are not looked at) */
    }
    switch (e->kind) {
    case EX_BINARY: keep = keep && (e->op == OP_PTR || e->op == OP_PTR2); break;
    case EX_IN:
    case EX_LIKE:
    case EX_BETWEEN: keep = false; break;
    case EX_FUNC:
        if (e->fdef ? returns_new(e->name) : true) keep = false;
        if (!e->fdef) { /* an aggregate: numbers come out of these, others keep values */
            AggKind k = aggregate_kind(e);
            keep = !(k == AGG_COUNT || k == AGG_COUNT_STAR || k == AGG_SUM || k == AGG_TOTAL || k == AGG_AVG) || e->distinct;
        }
        break;
    default: break;
    }
    mark_use(e->a, use, ncols, keep);
    mark_use(e->b, use, ncols, keep);
    mark_use(e->c, use, ncols, keep);
    for (int i = 0; i < e->nargs; i++) mark_use(e->args[i], use, ncols, keep);
    for (int i = 0; i < e->nagg_order; i++) mark_use(e->agg_order[i].e, use, ncols, true);
}

static void *pay_alloc(struct ColdStream *st, size_t n) {
    n = (n + 15) & ~(size_t)15;
    if (!st->pay || st->at + n > st->pay->n) {
        size_t size = n + 64 > PAY_CHUNK ? n + 64 : PAY_CHUNK;
        PayChunk *c = big_alloc(size, 4096);
        *c = (PayChunk){st->pay, size};
        st->pay = c;
        st->at = 64;
    }
    void *p = (char *)st->pay + st->at;
    st->at += n;
    return p;
}

static void *value_room(struct ColdStream *st, int c, size_t n) {
    return st->use[c] == COL_KEPT ? pay_alloc(st, n) : arena_alloc_raw(&st->block, n);
}

/* Rows of a block, in rowid order; in_page: data lies in the mapping. */
static bool stream_row(void *ud, int64_t rowid, const uint8_t *data, uint32_t len) {
    struct ColdStream *st = ud;
    int ncols = st->t->ncols;
    Row *r = (Row *)(void *)(st->rows + st->row_size * st->n++);
    r->rowid = rowid;
    r->refs = 1;
    r->chunked = 0;
    bool in_page = bt_in_page(len);
    Dec d = {data, data + len, true};
    for (int c = 0; c < ncols; c++) {
        Value *v = &r->vals[c];
        memset(v, 0, sizeof *v);
        if (d.p == d.end) continue; /* NULL */
        if (!st->use[c]) {
            dec_skip(&d);
            continue;
        }
        const uint8_t *f = dec_vector_at(&d, &v->n);
        if (f) {
            v->type = VT_VECTOR;
            if (in_page && ((uintptr_t)f & 3) == 0) {
                v->u.v = (const float *)(const void *)f;
            } else {
                float *x = value_room(st, c, sizeof(float) * v->n + 4);
                memcpy(x, f, sizeof(float) * v->n);
                v->u.v = x;
            }
            continue;
        }
        *v = dec_value(&d, &st->block);
        if (!in_page && (v->type == VT_TEXT || v->type == VT_BLOB)) {
            char *x = value_room(st, c, v->n + 1);
            memcpy(x, v->u.s, v->n);
            v->u.s = x;
        }
    }
    return d.ok;
}

static bool stream_block(Db *db, Table *to) {
    struct ColdStream *st = to->stream;
    to->rows.len = st->n = 0;
    arena_reset(&st->block);
    uint64_t want = st->end - st->next < BLOCK ? st->end - st->next : BLOCK;
    if (!want) return true;
    cold_charge(st->t, want);
    if (!bt_slice(db->pager, st->t->root, st->next, want, stream_row, st) || st->n != want) return false;
    st->next += want;
    to->rows.len = st->n;
    return true;
}

static bool stream_start(Scan *sc, Table *t, Table *to, uint64_t from, uint64_t n) {
    const Select *s = sc->ctx->sel;
    struct ColdStream *st = to->stream = xcalloc(1, sizeof *st);
    st->t = t;
    st->next = from;
    st->end = from + n;
    st->use = xcalloc((size_t)to->ncols + 1, 1);
    for (int i = 0; i < s->ncols; i++) mark_use(s->cols[i].e, st->use, to->ncols, true);
    for (int i = 0; i < s->norder; i++) mark_use(s->order[i].e, st->use, to->ncols, true);
    for (int i = 0; i < s->ngroup; i++) mark_use(s->group[i], st->use, to->ncols, true);
    mark_use(s->having, st->use, to->ncols, true);
    mark_use(s->where, st->use, to->ncols, false);
    st->row_size = (sizeof(Row) + sizeof(Value) * (size_t)to->ncols + 15) & ~(size_t)15;
    st->rows = xmalloc(st->row_size * BLOCK);
    arena_init(&st->block, 64 * 1024);
    rows_reserve(to, BLOCK);
    for (size_t i = 0; i < BLOCK; i++) to->rows.items[i] = (Row *)(void *)(st->rows + st->row_size * i);
    return stream_block(sc->ctx->db, to);
}

static void stream_end(Table *to) {
    struct ColdStream *st = to->stream;
    if (!st) return;
    to->stream = NULL;
    to->rows.len = 0; /* (they are not rows of its own) */
    for (PayChunk *c = st->pay, *next; c; c = next) {
        next = c->next;
        big_free(c, c->n);
    }
    arena_free(&st->block);
    free(st->rows);
    free(st->use);
    free(st);
}

bool cold_next(Scan *sc, bool *ok) {
    Table *to = sc->sl->src[0].t;
    if (stream_block(sc->ctx->db, to)) return to->rows.len > 0;
    *ok = false;
    ((Db *)sc->ctx->db)->load_failed = true;
    return db_error(sc->ctx->err, "internal_error", ERR_AT_STATEMENT, "statement failed");
}

/* Is passing through t once cheaper than reading it into memory? The first
 * time, yes; and always when it would not fit there. */
static bool stream_pays(Db *db, const Table *t) {
    if (__atomic_load_n(&t->cold_work, __ATOMIC_RELAXED) <= t->root_rows / 2) return true;
    uint64_t row = 0;
    return bt_row_bytes(db->pager, t->root, &row) && mem_full((size_t)((row + 64) * t->root_rows));
}

/* ---- joins ----
 *
 * A term `k.id = expression of one other source j` (ON or WHERE), once j
 * has few rows in memory, names the only rows of k that can join: the
 * expression's values. A LEFT JOIN's ON says nothing about the tables
 * before it. */

/* The one source e reads, -1 for none (a constant), -2 for others or a
 * node that is not computed from its row alone. */
static int one_source(const SourceList *sl, const Expr *e) {
    if (!e || e->konst) return -1;
    if (e->kind == EX_COLUMN) return e->depth == 0 ? access_src_of_col(sl, e->col) : -1;
    if (e->sub || e->kind == EX_SUBQUERY || e->kind == EX_EXISTS || e->win || e->kind == EX_MATCH ||
        e->kind == EX_FTS_AUX || e->kind == EX_STAR || (e->kind == EX_FUNC && !e->fdef)) {
        return -2;
    }
    int one = -1;
    for (int i = -3; i < e->nargs; i++) {
        int s = one_source(sl, i == -3 ? e->a : i == -2 ? e->b : i == -1 ? e->c : e->args[i]);
        if (s == -2 || (s >= 0 && one >= 0 && s != one)) return -2;
        if (s >= 0) one = s;
    }
    return one;
}

typedef struct JoinFill {
    Scan *sc;
    int k;             /* the source to fill */
    const Table *t;    /* its table in the file */
    const bool *open;  /* per source: a stand-in still empty */
} JoinFill;

/* The rows of k whose column col equals key for some row of source j
 * (j < 0: key is a constant): by the values the key takes over j's rows. */
static bool key_values(const JoinFill *f, int j, const Expr *c, bool rowid, const Expr *key, Need *need) {
    Scan *sc = f->sc;
    EvalCtx *ctx = sc->ctx;
    const Table *from = j >= 0 ? sc->sl->src[j].t : NULL;
    size_t n = from ? from->rows.len : 1;
    if (n * descent(ctx->db, f->t) > f->t->root_rows) return false;
    /* what the comparison converts (as access.c eq_term) */
    int fa = rowid ? AFF_INTEGER : c->aff;
    int fb = key->kind == EX_COLUMN ? key->aff : key->kind == EX_CAST ? key->cast_aff : -1;
    bool num_a = fa >= AFF_NUMERIC, num_b = fb >= AFF_NUMERIC;
    if ((num_b && !num_a) || (fa == -1 && fb == AFF_TEXT)) return false; /* the column's side */
    int64_t *ids = arena_alloc_raw(ctx->arena, sizeof *ids * (n + 1));
    KeyRange *r = rowid ? NULL : arena_alloc_raw(ctx->arena, sizeof *r * (n + 1));
    size_t m = 0;
    for (size_t i = 0; i < n; i++) {
        if (from) scan_fill(sc, j, from->rows.items[i]);
        Value v;
        DbError *saved = ctx->err, scratch = {0};
        ctx->err = &scratch;
        bool ok = eval_expr(ctx, key, &v);
        ctx->err = saved;
        if (!ok) return false; /* (the join reports it) */
        if (num_a) v = apply_affinity(ctx->arena, v, AFF_NUMERIC);
        else if (fa == AFF_TEXT && fb == -1) v = apply_affinity(ctx->arena, v, AFF_TEXT);
        if (v.type == VT_NULL) continue;
        if (r) ids[m++] = (int64_t)colidx_prefix(v);
        else if (v.type == VT_INT) ids[m++] = v.u.i;
    }
    m = (size_t)unique_ids(ids, m);
    if (!r) {
        need->ids = ids;
        need->nids = (int)m;
        return true;
    }
    for (size_t i = 0; i < m; i++) r[i].lo = r[i].hi = (uint64_t)ids[i];
    bool missing;
    return index_rows(sc, f->t, access_level_col(sc->sl, f->k, c), r, (int)m, need, &missing);
}

static bool join_term(const JoinFill *f, const Expr *w, Need *need) {
    if (!w || w->kind != EX_BINARY) return false;
    if (w->op == OP_AND) return join_term(f, w->a, need) || join_term(f, w->b, need);
    if (w->op != OP_EQ || w->coll) return false;
    const SourceList *sl = f->sc->sl;
    for (int side = 0; side < 2; side++) {
        const Expr *c = side ? w->b : w->a, *key = side ? w->a : w->b;
        int col = access_level_col(sl, f->k, c);
        bool rowid = col == f->t->ncols || col == f->t->ipk;
        if (col < 0 || (!rowid && !colidx_of(f->t, col))) continue;
        int j = one_source(sl, key);
        if (j == -2 || j == f->k || (j >= 0 && (f->open[j] || sl->src[j].lateral))) continue;
        if (key_values(f, j, c, rowid, key, need)) return true;
    }
    return false;
}

static bool join_need(const JoinFill *f, const Expr *where, Need *need) {
    memset(need, 0, sizeof *need);
    if (join_term(f, where, need)) return true;
    for (int j = f->k ? f->k : 1; j < f->sc->sl->n; j++) {
        const FromItem *it = &f->sc->items[j];
        if ((j == f->k || it->join != JOIN_LEFT) && join_term(f, it->on, need)) return true;
    }
    return false;
}

static bool cannot_read(Scan *sc) {
    ((Db *)sc->ctx->db)->load_failed = true;
    return db_error(sc->ctx->err, "internal_error", ERR_AT_STATEMENT, "statement failed");
}

/* Stand-ins are filled as soon as a term names their rows; when none can
 * be, the first one left is read whole. */
static bool fill_join(Scan *sc, const Expr *where) {
    Db *db = sc->ctx->db;
    int n = sc->sl->n, left = 0;
    bool *open = arena_alloc(sc->ctx->arena, sizeof(bool) * (size_t)n);
    for (int k = 0; k < n; k++) {
        const Table *to = sc->sl->src[k].t;
        left += open[k] = to->origin && !to->cold_work;
    }
    while (left) {
        int got = -1, first = -1;
        for (int k = 0; k < n && got < 0; k++) {
            if (!open[k]) continue;
            if (first < 0) first = k;
            Table *to = sc->sl->src[k].t, *t = to->origin;
            JoinFill f = {sc, k, t, open};
            Need need;
            if (!join_need(&f, where, &need) || !cold_charge(t, (uint64_t)need.nids * descent(db, t))) continue;
            if (!read_need(db, t, to, &need)) return cannot_read(sc);
            got = k;
        }
        if (got < 0) {
            Table *t = sc->sl->src[first].t->origin;
            if (!store_ready(db, t)) return cannot_read(sc);
            sc->sl->src[first].t = t;
            got = first;
        }
        open[got] = false;
        left--;
    }
    return true;
}

/* The k nearest rows through the index in the file. */
static bool vector_search(Scan *sc, Table *t, Table *to, const Expr *where) {
    if (!sc->topk_e || !cold_charge(t, 0)) return false;
    bool ok = vindex_cold_topk(sc, t, to, where);
    cold_charge(t, sc->rows_read * descent(sc->ctx->db, t));
    return ok;
}

/* An index whose data is not in the file yet would answer the query: the
 * table is read and the index made, once, for all later ones (it is stored
 * after the statement), if there is memory for that. */
static bool make_index(const Db *db, const Table *t) {
    uint64_t row = 0;
    return !db->hub && !db->in_txn && bt_row_bytes(db->pager, t->root, &row) &&
           !mem_full((size_t)((row + 64) * t->root_rows));
}

static bool index_missing(Scan *sc, const Table *t) { /* a vector index */
    const Db *db = sc->ctx->db;
    int col;
    bool l2;
    const Expr *q;
    uint64_t seq;
    const DirEntry *e;
    const char *name, *method;
    return vindex_for_topk(sc, t, &col, &l2, &q, &seq, &e, &name, &method) && !e && make_index(db, t);
}

bool cold_fill(Scan *sc, const Expr *where) {
    if (sc->sl->n > 1) return fill_join(sc, where);
    Table *to = sc->sl->n ? sc->sl->src[0].t : NULL, *t = to ? to->origin : NULL;
    if (!t || to->cold_work) return true; /* (filled before: a scan run again) */
    Db *db = sc->ctx->db;
    Need need;
    bool ok = true;
    bool known = find_need(sc, t, where, &need, &ok);
    if (known && ok && need.n <= t->root_rows / 4 &&
        cold_charge(t, need.ids ? (uint64_t)need.nids * descent(db, t) : need.n + 2 * descent(db, t))) {
        ok = read_need(db, t, to, &need);
    } else if (ok && vector_search(sc, t, to, where)) {
        to->cold_work = 1;
    } else if (ok && need.col >= 0 && make_index(db, t)) {
        ok = store_ready(db, t);
        if (ok) colidx_build_now(t, need.col); /* (stored after the statement) */
        sc->sl->src[0].t = t;
    } else if (ok && sc->can_stream && !(known && need.ids) && stream_pays(db, t) && !index_missing(sc, t)) {
        to->cold_work = 1;
        to->last_rowid = t->last_rowid;
        ok = stream_start(sc, t, to, known ? need.from : 0, known ? need.n : t->root_rows);
    } else if (ok) {
        ok = store_ready(db, t);
        sc->sl->src[0].t = t;
    }
    return ok || cannot_read(sc);
}

void cold_end(Db *db) {
    for (size_t i = 0; i < db->colds.len; i++) {
        struct ColdTable *c = &db->colds.items[i];
        if (!c->busy) continue;
        c->busy = false;
        c->t->origin = NULL;
        c->t->cold_work = 0;
        stream_end(c->t);
        rows_free(c->t);
        table_touch(c->t);
    }
    while (db->colds.len > KEEP) table_free(vec_pop(&db->colds).t);
}

void cold_free(Db *db) {
    for (size_t i = 0; i < db->colds.len; i++) table_free(db->colds.items[i].t);
    vec_free(&db->colds);
}
