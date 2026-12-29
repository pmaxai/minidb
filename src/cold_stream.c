#include "cold_int.h"

#include "aggregate.h"
#include "bigmem.h"
#include "btree.h"
#include "codec.h"
#include "colcache.h"
#include "cold_cover.h"
#include "coltree.h"
#include "labels.h"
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

enum { BLOCK = 1024, PAY_CHUNK = 2 << 20, TERMS = 4 };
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
    bool light;          /* few columns are read: less than half of what reading the table takes */
    NumTerm term[TERMS]; /* WHERE's first terms, if they are simple: rows that one of them is */
    int nterms;          /* … false for do not come */
    uint8_t *termed;     /* … per column: it is in one */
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
static void mark_use(EvalCtx *ctx, const Expr *e, uint8_t *use, int ncols, bool keep) {
    if (!e || e->konst) return;
    if (e->kind == EX_COLUMN) {
        uint8_t u = keep ? COL_KEPT : COL_READ;
        if (e->depth == 0 && e->col >= 0 && e->col < ncols && use[e->col] < u) use[e->col] = u;
        return;
    }
    const bool listed = e->sub && (e->sub->ran || check_unrun(ctx, (Expr *)e)) && e->sub->ran && !e->sub->no_memo;
    if ((e->sub && !listed) || e->win || e->kind == EX_STAR || e->kind == EX_MATCH || e->kind == EX_FTS_AUX) memset(use, COL_KEPT, (size_t)ncols);
    for (int i = 0; listed && i < e->sub->nouter; i++) mark_use(ctx, e->sub->outer[i], use, ncols, true);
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
    mark_use(ctx, e->a, use, ncols, keep);
    mark_use(ctx, e->b, use, ncols, keep);
    mark_use(ctx, e->c, use, ncols, keep);
    for (int i = 0; i < e->nargs; i++) mark_use(ctx, e->args[i], use, ncols, keep);
    for (int i = 0; i < e->nagg_order; i++) mark_use(ctx, e->agg_order[i].e, use, ncols, true);
}

void cold_columns_used(const Scan *sc, uint8_t *use, int ncols) {
    EvalCtx *ctx = sc->ctx;
    const Select *s = ctx->sel;
    for (int i = 0; i < s->ncols; i++) mark_use(ctx, s->cols[i].e, use, ncols, true);
    for (int i = 0; i < s->norder; i++) mark_use(ctx, s->order[i].e, use, ncols, true);
    for (int i = 0; i < s->ngroup; i++) mark_use(ctx, s->group[i], use, ncols, true);
    mark_use(ctx, s->having, use, ncols, true);
    mark_use(ctx, s->where, use, ncols, false);
    for (int i = 1; i < sc->sl->n; i++) mark_use(ctx, sc->items[i].on, use, ncols, false);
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

/* Is x certainly not true for v, the value of its column? (Values of other
 * kinds than the constant, and NULLs, are for the evaluator.) */
static inline bool is_false(const NumTerm *x, const Value *v) {
    int c;
    if (v->type == VT_INT && x->k.type == VT_INT) {
        c = (v->u.i > x->k.u.i) - (v->u.i < x->k.u.i);
    } else if (x->k.type == VT_NULL) { /* IS (NOT) NULL */
        return (v->type == VT_NULL) != (x->op == OP_EQ);
    } else if ((v->type == VT_TEXT && x->k.type == VT_TEXT) ||
               ((v->type == VT_INT || v->type == VT_REAL) && (x->k.type == VT_INT || x->k.type == VT_REAL))) {
        c = value_compare(*v, x->k);
    } else {
        return false;
    }
    switch (x->op) {
    case OP_EQ: return c != 0;
    case OP_NE: return c == 0;
    case OP_LT: return c >= 0;
    case OP_LE: return c > 0;
    case OP_GT: return c <= 0;
    case OP_GE: return c < 0;
    default: return false;
    }
}

/* Column c of row r has its value: can the row still pass? */
static inline bool passes_still(const struct ColdStream *st, const Row *r, int c) {
    for (int i = 0; i < st->nterms; i++) {
        if (st->term[i].col == c && is_false(&st->term[i], &r->vals[c])) return false;
    }
    return true;
}

/* w with `column BETWEEN x AND y` as two comparisons. */
static const Expr *between_split(Arena *a, const Expr *w) {
    const bool and = w && w->kind == EX_BINARY && w->op == OP_AND;
    if (!and && (!w || w->kind != EX_BETWEEN || w->negated || w->a->kind != EX_COLUMN)) return w;
    Expr *e = arena_alloc(a, sizeof *e);
    *e = (Expr){.kind = EX_BINARY, .op = OP_AND, .off = w->off};
    if (and) {
        e->a = (Expr *)between_split(a, w->a);
        e->b = (Expr *)between_split(a, w->b);
        return e;
    }
    e->a = arena_alloc(a, sizeof *e);
    e->b = arena_alloc(a, sizeof *e);
    *e->a = (Expr){.kind = EX_BINARY, .op = OP_GE, .a = w->a, .b = w->b, .coll = w->coll, .off = w->off};
    *e->b = (Expr){.kind = EX_BINARY, .op = OP_LE, .a = w->a, .b = w->c, .coll = w->coll, .off = w->off};
    return e;
}

/* Can computing e for a row not be an error? */
static bool never_fails(const Expr *e) {
    if (!e || e->konst) return true;
    if (e->sub || e->win || (e->kind != EX_COLUMN && e->kind != EX_LITERAL && e->kind != EX_BINARY && e->kind != EX_UNARY && e->kind != EX_BETWEEN && e->kind != EX_IN &&
                             e->kind != EX_COLLATE && (e->kind != EX_LIKE || e->c))) return false;
    if (e->op == OP_PTR || e->op == OP_PTR2 || !never_fails(e->a) || !never_fails(e->b) || !never_fails(e->c)) return false;
    for (int i = 0; i < e->nargs; i++) {
        if (!never_fails(e->args[i])) return false;
    }
    return true;
}

/* The terms of w that is_false knows (up to one that could be an error for a
 * row that a later one rejects). */
static void simple_terms(struct ColdStream *st, const Scan *sc, const Expr *w, const Table *to) {
    const Expr *t[AND_TERMS];
    st->termed = xcalloc((size_t)to->ncols + 1, 1);
    const int n = narrow_terms(between_split(sc->ctx->arena, w), t, 0);
    for (int i = 0; i < n && st->nterms < TERMS; i++) {
        NumTerm *x = &st->term[st->nterms];
        *x = (NumTerm){0};
        if (colcache_term(sc->ctx, t[i], to, x) && !x->tree && x->col >= 0 && x->col < to->ncols && x->col != to->ipk && st->use[x->col]) {
            st->termed[x->col] = 1;
            st->nterms++;
        } else if (!never_fails(t[i])) {
            return;
        }
    }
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
        if (d.p == d.end) { /* (the row is older than the column) */
            if (st->t->cols[c].fill) *v = *st->t->cols[c].fill;
            else memset(v, 0, sizeof *v); /* NULL */
            if (!st->termed[c] || passes_still(st, r, c)) continue;
            st->n--;
            return true;
        }
        if (!st->use[c]) {
            memset(v, 0, sizeof *v);
            dec_pass(&d);
            continue;
        }
        if (dec_number(&d, v)) {
            if (!st->termed[c] || passes_still(st, r, c)) continue;
            st->n--;
            return true;
        }
        memset(v, 0, sizeof *v);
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
        if (st->termed[c] && d.ok && !passes_still(st, r, c)) {
            st->n--;
            return true;
        }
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
    for (size_t i = 0; i < want; i++) {
        Row *r = (Row *)(void *)(st->rows + st->row_size * st->n);
        r->refs = 1;
        r->chunked = 0;
        r->rowid = cold_cover_row(st->cover, st->next + i, r->vals, text);
        bool pass = true;
        for (int c = 0; c < st->t->ncols && pass && st->nterms; c++) pass = !st->termed[c] || passes_still(st, r, c);
        if (!pass) continue;
        st->n++;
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

/* The next rows; none (to->rows.len 0): there are no more. */
static bool stream_block(Db *db, Table *to) {
    struct ColdStream *st = to->stream;
    to->rows.len = st->n = 0;
    while (!st->n && st->next < st->end) {
        arena_reset(&st->block);
        const uint64_t want = st->end - st->next < BLOCK ? st->end - st->next : BLOCK;
        if (st->cover) {
            cover_block(st, (size_t)want);
        } else {
            cold_charge(st->t, st->light ? want / 2 : want);
            if (!bt_slice(db->pager, st->t->root, st->next, want, stream_row, st)) return false;
        }
        st->next += want;
    }
    to->rows.len = st->n;
    return true;
}

/* ORDER BY column DESC LIMIT k: the k best of the last rows are a bound for all
 * others, one more term. (The newest rows, wanted most often, come last: each
 * before them would be one of the best so far.) */
static bool cut_by_last(Scan *sc, struct ColdStream *st, Table *to, const Expr *where) {
    enum { MOST = 4096 };
    const size_t k = sc->first_rows > 0 && sc->first_rows <= MOST ? (size_t)sc->first_rows : 0, blocks = 1 + 4 * k / BLOCK;
    const uint64_t end = st->end;
    const int col = sc->order_by;
    if (!k || !sc->last_rows || sc->order_rowid || sc->order_coll || col < 0 || col >= to->ncols || !st->use[col] || st->nterms == TERMS || st->next || end < 8 * blocks * BLOCK) return true;
    EvalCtx *ctx = sc->ctx;
    const EvalCtx was = *ctx;
    Value *best = arena_alloc_raw(ctx->arena, sizeof *best * (k + 1));
    size_t have = 0;
    bool ok = true;
    for (size_t b = 1; b <= blocks && ok; b++) {
        st->next = end - b * BLOCK;
        st->end = st->next + BLOCK;
        ok = stream_block(ctx->db, to);
        for (size_t i = ok ? to->rows.len : 0; i-- > 0;) { /* (the last one first: the others are not as good then) */
            const Row *r = to->rows.items[i];
            const Value v = r->vals[col];
            Value yes = v_int(1);
            if (v.type == VT_NULL || (have == k && value_compare(v, best[k - 1]) <= 0)) continue;
            size_t at = 0;
            for (size_t hi = have; at < hi;) {
                const size_t mid = (at + hi) / 2;
                if (value_compare(v, best[mid]) > 0) hi = mid;
                else at = mid + 1;
            }
            ctx->row = r->vals;
            ctx->rowid = r->rowid;
            if (where && (!eval_quiet(ctx, where, &yes) || value_truth(yes) != 1)) continue;
            if (have < k) have++;
            memmove(best + at + 1, best + at, sizeof *best * (have - 1 - at));
            best[at] = value_copy(ctx->arena, v);
        }
    }
    st->end = end;
    __atomic_sub_fetch(&st->t->cold_work, blocks * BLOCK, __ATOMIC_RELAXED); /* (they come again) */
    *ctx = was;
    if (ok && have == k) {
        st->term[st->nterms++] = (NumTerm){.col = col, .op = OP_GE, .k = best[k - 1]};
        st->termed[col] = 1;
    }
    st->next = 0;
    return ok;
}

bool cold_stream_start(Scan *sc, Table *t, Table *to, uint64_t from, uint64_t n) {
    const Select *s = sc->ctx->sel;
    struct ColdStream *st = to->stream = xcalloc(1, sizeof *st);
    st->t = t;
    st->next = from;
    st->end = from + n;
    st->use = xcalloc((size_t)to->ncols + 1, 1);
    cold_columns_used(sc, st->use, to->ncols);
    simple_terms(st, sc, s->where, to);
    int used = 0;
    for (int c = 0; c < to->ncols; c++) used += st->use[c] != 0 && c != to->ipk;
    st->light = used * 2 <= to->ncols;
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
    } else {
        sc->nrun = labels_sorted(to, sc->run_cols, 2);
        if (!cut_by_last(sc, st, to, s->where)) return false;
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
    free(st->termed);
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
