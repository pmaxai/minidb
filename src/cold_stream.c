#include "cold_int.h"

#include "aggregate.h"
#include "bigmem.h"
#include "btree.h"
#include "codec.h"
#include "cold_cover.h"
#include "rowmem.h"
#include "rows.h"

#include <string.h>

/* One scan over a whole table (or a large part of it) that nobody else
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
    ColdCover *cover;    /* the columns read come from an index */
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

/* The next rows from an index's data. */
static void cover_block(struct ColdStream *st, size_t want) {
    char text[2][8];
    for (; st->n < want; st->n++) {
        Row *r = (Row *)(void *)(st->rows + st->row_size * st->n);
        r->refs = 1;
        r->chunked = 0;
        r->rowid = cold_cover_row(st->cover, st->next + st->n, r->vals, text);
        for (int c = 0; c < st->t->ncols; c++) {
            Value *v = &r->vals[c];
            if (c == st->t->ipk && st->use[c]) *v = v_int(r->rowid);
            if (!st->use[c] || v->type != VT_TEXT) continue;
            char *x = value_room(st, c, 8);
            memcpy(x, v->u.s, 8);
            v->u.s = x;
        }
    }
}

static bool stream_block(Db *db, Table *to) {
    struct ColdStream *st = to->stream;
    to->rows.len = st->n = 0;
    arena_reset(&st->block);
    uint64_t want = st->end - st->next < BLOCK ? st->end - st->next : BLOCK;
    if (!want) return true;
    if (st->cover) {
        cover_block(st, (size_t)want);
        st->next += want;
        to->rows.len = st->n;
        return true;
    }
    cold_charge(st->t, want);
    if (!bt_slice(db->pager, st->t->root, st->next, want, stream_row, st) || st->n != want) return false;
    st->next += want;
    to->rows.len = st->n;
    return true;
}

bool cold_stream_start(Scan *sc, Table *t, Table *to, uint64_t from, uint64_t n) {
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
    st->rows = xcalloc(BLOCK, st->row_size);
    arena_init(&st->block, 64 * 1024);
    rows_reserve(to, BLOCK);
    for (size_t i = 0; i < BLOCK; i++) to->rows.items[i] = (Row *)(void *)(st->rows + st->row_size * i);
    Db *db = sc->ctx->db;
    if (sc->any_order && !from && n == t->root_rows && sc->first_rows < 0) st->cover = cold_cover_open(db, t, st->use);
    if (st->cover) {
        cold_charge(t, n / 8);
        sc->nrun = cold_cover_sorted(st->cover, sc->run_cols);
        plan_note(db, "SCAN %s USING COVERING %s", sc->sl->src[0].name, cold_cover_name(st->cover));
    }
    return stream_block(db, to);
}

void cold_stream_end(Table *to) {
    struct ColdStream *st = to->stream;
    if (!st) return;
    to->stream = NULL;
    to->rows.len = 0; /* (they are not rows of its own) */
    for (PayChunk *c = st->pay, *next; c; c = next) {
        next = c->next;
        big_free(c, c->n);
    }
    cold_cover_free(st->cover);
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
bool cold_stream_pays(Db *db, const Table *t) {
    if (__atomic_load_n(&t->cold_work, __ATOMIC_RELAXED) <= t->root_rows / 2) return true;
    uint64_t row = 0;
    return bt_row_bytes(db->pager, t->root, &row) && mem_full((size_t)((row + 64) * t->root_rows));
}
