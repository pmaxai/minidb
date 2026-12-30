#include "cold_int.h"

#include "aggregate.h"
#include "bigmem.h"
#include "blocks.h"
#include "btree.h"
#include "codec.h"
#include "colcache.h"
#include "cold_cover.h"
#include "coltree.h"
#include "functions.h"
#include "labels.h"
#include "rowmem.h"
#include "rows.h"
#include "threads.h"

#include <string.h>

/* One scan over a whole table (or a large part of it) that nobody else
 * wants yet: its rows pass through the stand-in in blocks, without being
 * kept. Texts and blobs are used where they lie in the mapped file (its
 * pages stay as they are while the statement runs); values that must be
 * copied (vectors, for their alignment, and values in page chains) stay
 * until the statement ends only where the query may keep them, and
 * columns it does not read are not decoded. */

#if defined(FROM_FEW_ROWS) || defined(STREAM_SMALL) /* (tools/cold_probes.sh, tools/races.sh) */
enum { BLOCK = 16, EACH = 2 };
#else
enum { BLOCK = 1024, EACH = 16 /* blocks for a thread to read ahead: fewer are not worth it */ };
#endif
enum { MOST_AHEAD = 15 /* threads */, SLOTS = 2 * MOST_AHEAD + 4, PAY_CHUNK = 2 << 20, TERMS = 4, SIDES = 12 };
enum { COL_UNUSED = 0, COL_READ = 1, COL_KEPT = 2 };

typedef struct PayChunk {
    struct PayChunk *next;
    size_t n;
} PayChunk;

/* Room for a block of rows (each used by one thread at a time). */
typedef struct Slot {
    struct ColdStream *st;
    char *rows;          /* the block's rows, */
    Row **row;           /* … each of them, */
    size_t n;            /* … so many */
    Arena block;         /* copied values of this block */
    PayChunk *pay;       /* … of the statement (bigmem.h) */
    size_t at;
    THREADS_APART;
} Slot;

struct ColdStream {
    Table *t;            /* the table in the file */
    Db *db;
    Pager *pager;
    uint64_t next, end;  /* rows still to come */
    uint8_t *use;        /* per column COL_… */
    size_t row_size;
    Slot slot[SLOTS];    /* the first one, or all when other threads read ahead */
    int served;          /* blocks so far */
    bool passed;         /* a scan came to the end of them */
    Blocks *ahead;       /* … they do, from this row on: */
    uint64_t ahead_from;
    ColdCover *cover;    /* the columns read come from an index */
    bool light;          /* few columns are read: less than half of what reading the table takes */
    NumTerm term[TERMS]; /* WHERE's first terms, if they are simple: rows that one of them is */
    int nterms;          /* … false for do not come */
    uint8_t *termed;     /* … per column: it is in one */
    NumTerm side[SIDES]; /* … and the sides of an OR, or the values of a list: rows that none of them is true for */
    int nsides, side_end; /* … do not come (known before column side_end; -1: no such term) */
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

/* How e uses the columns of the one source: its value may be kept, or it is
 * worked out for a group when the rows are gone. */
enum { NOW = 0, KEEPS = 1, LATER = 2 };
static void mark_use(EvalCtx *ctx, const Expr *e, uint8_t *use, int ncols, int keep) {
    if (!e || e->konst) return;
    if (e->kind == EX_COLUMN) {
        uint8_t u = keep ? COL_KEPT : COL_READ;
        if (e->depth == 0 && e->col >= 0 && e->col < ncols && use[e->col] < u) use[e->col] = u;
        return;
    }
    const bool listed = e->sub && (e->sub->ran || check_unrun(ctx, (Expr *)e)) && e->sub->ran && !e->sub->no_memo;
    if ((e->sub && !listed) || e->win || e->kind == EX_STAR || e->kind == EX_MATCH || e->kind == EX_FTS_AUX) memset(use, COL_KEPT, (size_t)ncols);
    for (int i = 0; listed && i < e->sub->nouter; i++) mark_use(ctx, e->sub->outer[i], use, ncols, KEEPS);
    const int own = keep == LATER ? LATER : NOW; /* (what makes a new value) */
    switch (e->kind) {
    case EX_BINARY: keep = keep && (e->op == OP_PTR || e->op == OP_PTR2) ? keep : own; break;
    case EX_IN:
    case EX_LIKE:
    case EX_BETWEEN: keep = own; break;
    case EX_FUNC:
        if (e->fdef && returns_new(e->name)) keep = own;
        if (!e->fdef) { /* an aggregate: numbers come out of these, others keep values */
            AggKind k = aggregate_kind(e);
            keep = !(k == AGG_COUNT || k == AGG_COUNT_STAR || k == AGG_SUM || k == AGG_TOTAL || k == AGG_AVG) || e->distinct ? KEEPS : NOW;
        }
        break;
    default: break;
    }
    mark_use(ctx, e->a, use, ncols, keep);
    mark_use(ctx, e->b, use, ncols, keep);
    mark_use(ctx, e->c, use, ncols, keep);
    for (int i = 0; i < e->nargs; i++) mark_use(ctx, e->args[i], use, ncols, keep);
    for (int i = 0; i < e->nagg_order; i++) mark_use(ctx, e->agg_order[i].e, use, ncols, KEEPS);
}

void cold_columns_used(const Scan *sc, uint8_t *use, int ncols) {
    EvalCtx *ctx = sc->ctx;
    const Select *s = ctx->sel;
    bool grouped = s->ngroup || s->having;
    for (int i = 0; i < s->ncols && !grouped; i++) grouped = agg_find(s->cols[i].e) != NULL;
    for (int i = 0; i < s->norder && !grouped; i++) grouped = agg_find(s->order[i].e) != NULL;
    const int shown = grouped ? LATER : KEEPS;
    for (int i = 0; i < s->ncols; i++) mark_use(ctx, s->cols[i].e, use, ncols, shown);
    for (int i = 0; i < s->norder; i++) mark_use(ctx, order_term(s, i), use, ncols, shown);
    for (int i = 0; i < s->ngroup; i++) mark_use(ctx, s->group[i], use, ncols, KEEPS);
    mark_use(ctx, s->having, use, ncols, shown);
    mark_use(ctx, s->where, use, ncols, NOW);
    for (int i = 1; i < sc->sl->n; i++) mark_use(ctx, sc->items[i].on, use, ncols, NOW);
}

/* What of a query makes no difference between a row and several with the same values. */
typedef struct Alike {
    int ipk;
    bool all;    /* aggregates that such a row more does not change, */
    bool counts; /* … and count(): it has to know how many there are */
} Alike;

/* e gives the same for rows with the same values. */
static bool by_values(const Expr *e, Alike *k) {
    if (!e || e->konst) return true;
    if (e->sub || e->win || e->kind == EX_STAR || e->kind == EX_MATCH || e->kind == EX_FTS_AUX) return false;
    if (e->kind == EX_COLUMN) return e->depth > 0 || (e->col >= 0 && e->col != k->ipk);
    if (e->kind == EX_FUNC && e->fdef && e->fdef->nondet) return false;
    if (e->kind == EX_FUNC && !e->fdef) {
        const AggKind is = aggregate_kind(e);
        const bool counts = !e->distinct && (is == AGG_COUNT || is == AGG_COUNT_STAR);
        if (!e->distinct && is != AGG_MIN && is != AGG_MAX && !counts) return false;
        k->all = true;
        k->counts = k->counts || counts;
    }
    for (int i = 0; i < e->nargs; i++) {
        if (!by_values(e->args[i], k)) return false;
    }
    for (int i = 0; i < e->nagg_order; i++) {
        if (!by_values(e->agg_order[i].e, k)) return false;
    }
    return by_values(e->a, k) && by_values(e->b, k) && by_values(e->c, k);
}

/* Would one of the rows that have the same values in the columns read do for all of them? (1; 2: if it is known how many they are) */
static int once_does(const Scan *sc, const Select *s, int ipk) {
    Alike k = {.ipk = ipk};
    for (int i = 0; i < s->ncols; i++) {
        if (!by_values(s->cols[i].e, &k)) return 0;
    }
    for (int i = 0; i < s->norder; i++) {
        if (!by_values(order_term(s, i), &k)) return 0;
    }
    for (int i = 0; i < s->ngroup; i++) {
        if (!by_values(s->group[i], &k)) return 0;
    }
    if (!by_values(s->having, &k) || !by_values(s->where, &k) || s->nwin) return 0;
    if (k.counts) return sc->can_count ? 2 : 0;
    return k.all || s->ngroup || s->having || s->distinct || (s->as_set && !s->limit && !s->offset);
}

static void *pay_alloc(Slot *b, size_t n) {
    n = (n + 15) & ~(size_t)15;
    if (!b->pay || b->at + n > b->pay->n) {
        size_t size = n + 64 > PAY_CHUNK ? n + 64 : PAY_CHUNK;
        PayChunk *c = big_alloc(size, 4096);
        *c = (PayChunk){b->pay, size};
        b->pay = c;
        b->at = 64;
    }
    void *p = (char *)b->pay + b->at;
    b->at += n;
    return p;
}

static void *value_room(Slot *b, int c, size_t n) {
    return b->st->use[c] == COL_KEPT ? pay_alloc(b, n) : arena_alloc_raw(&b->block, n);
}

/* Is x certainly not true for v, the value of its column? (Values of other
 * kinds than the constant are for the evaluator.) */
static inline bool is_false(const NumTerm *x, const Value *v) {
    int c;
    if (v->type == VT_INT && x->k.type == VT_INT) {
        c = (v->u.i > x->k.u.i) - (v->u.i < x->k.u.i);
    } else if (x->k.type == VT_NULL) { /* IS (NOT) NULL */
        return (v->type == VT_NULL) != (x->op == OP_EQ);
    } else if (v->type == VT_NULL) {
        return true;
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

/* … all columns before side_end have: is no side of the OR true? */
static bool no_side(const struct ColdStream *st, const Row *r) {
    for (int i = 0; i < st->nsides; i++) {
        if (!is_false(&st->side[i], &r->vals[st->side[i].col])) return false;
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

/* Can is_false tell of the column of x? */
static bool tells(const struct ColdStream *st, const NumTerm *x, const Table *to) {
    return !x->tree && x->col >= 0 && x->col < to->ncols && x->col != to->ipk && st->use[x->col];
}

/* w's sides, if is_false knows all of them. */
static bool or_sides(struct ColdStream *st, const Scan *sc, const Expr *w, const Table *to) {
    if (w->kind == EX_BINARY && w->op == OP_OR) return or_sides(st, sc, w->a, to) && or_sides(st, sc, w->b, to);
    if (w->kind == EX_IN && (w->sub || w->negated || w->rown || !w->nargs || w->a->kind != EX_COLUMN)) return false;
    for (int i = 0; i < (w->kind == EX_IN ? w->nargs : 1); i++) {
        const Expr one = {.kind = EX_BINARY, .op = OP_EQ, .a = w->a, .b = w->kind == EX_IN ? w->args[i] : NULL, .coll = w->coll, .off = w->off};
        if (st->nsides == SIDES) return false;
        NumTerm *x = &st->side[st->nsides++];
        *x = (NumTerm){0};
        if (!colcache_term(sc->ctx, w->kind == EX_IN ? &one : w, to, x) || !tells(st, x, to)) return false;
        if (x->col >= st->side_end) st->side_end = x->col + 1;
    }
    return true;
}

/* The terms of w that is_false knows (up to one that could be an error for a
 * row that a later one rejects). */
static void simple_terms(struct ColdStream *st, const Scan *sc, const Expr *w, const Table *to) {
    const Expr *t[AND_TERMS];
    st->termed = xcalloc((size_t)to->ncols + 1, 1);
    const int n = narrow_terms(between_split(sc->ctx->arena, w), t, 0);
    st->side_end = -1;
    bool sided = false;
    for (int i = 0; i < n && st->nterms < TERMS; i++) {
        NumTerm *x = &st->term[st->nterms];
        *x = (NumTerm){0};
        if (colcache_term(sc->ctx, t[i], to, x) && tells(st, x, to)) {
            st->termed[x->col] = 1;
            st->nterms++;
            continue;
        }
        if (!sided && ((t[i]->kind == EX_BINARY && t[i]->op == OP_OR) || t[i]->kind == EX_IN)) {
            sided = or_sides(st, sc, t[i], to);
            if (sided) continue;
            st->nsides = 0;
            st->side_end = -1;
        }
        if (!never_fails(t[i])) return;
    }
}

/* Rows of a block, in rowid order; in_page: data lies in the mapping. */
static bool stream_row(void *ud, int64_t rowid, const uint8_t *data, uint32_t len) {
    Slot *b = ud;
    const struct ColdStream *st = b->st;
    const int ncols = st->t->ncols, ipk = st->t->ipk;
    Row *r = b->row[b->n++];
    r->rowid = rowid;
    r->refs = 1;
    r->chunked = 0;
    bool in_page = bt_in_page(len);
    Dec d = {data, data + len, true};
    for (int c = 0; c < ncols; c++) {
        if (c == st->side_end && no_side(st, r)) {
            b->n--;
            return true;
        }
        Value *v = &r->vals[c];
        if (c == ipk) { /* (always there: `rowid` in a subquery may be bound to it) */
            *v = v_int(rowid);
            if (d.p != d.end) dec_pass(&d);
            continue;
        }
        if (d.p == d.end) { /* (the row is older than the column) */
            if (st->t->cols[c].fill) *v = *st->t->cols[c].fill;
            else memset(v, 0, sizeof *v); /* NULL */
            if (!st->termed[c] || passes_still(st, r, c)) continue;
            b->n--;
            return true;
        }
        if (!st->use[c]) {
            memset(v, 0, sizeof *v);
            dec_pass(&d);
            continue;
        }
        if (dec_number(&d, v)) {
            if (!st->termed[c] || passes_still(st, r, c)) continue;
            b->n--;
            return true;
        }
        memset(v, 0, sizeof *v);
        const uint8_t *f = dec_vector_at(&d, &v->n);
        if (f) {
            v->type = VT_VECTOR;
            if (in_page && ((uintptr_t)f & 3) == 0) {
                v->u.v = (const float *)(const void *)f;
            } else {
                float *x = value_room(b, c, sizeof(float) * v->n + 4);
                memcpy(x, f, sizeof(float) * v->n);
                v->u.v = x;
            }
            continue;
        }
        *v = dec_value(&d, &b->block);
        if (st->termed[c] && d.ok && !passes_still(st, r, c)) {
            b->n--;
            return true;
        }
        if (!in_page && (v->type == VT_TEXT || v->type == VT_BLOB)) {
            char *x = value_room(b, c, v->n + 1);
            memcpy(x, v->u.s, v->n);
            v->u.s = x;
        }
    }
    if (st->side_end == ncols && d.ok && no_side(st, r)) b->n--;
    return d.ok;
}

/* The next rows from an index's data. */
static void cover_block(Slot *b, uint64_t from, size_t want) {
    const struct ColdStream *st = b->st;
    char text[2][8];
    for (size_t i = 0; i < want; i++) {
        Row *r = b->row[b->n];
        r->refs = 1;
        r->chunked = 0;
        r->rowid = cold_cover_row(st->cover, from + i, r->vals, text);
        bool pass = true;
        for (int c = 0; c < st->t->ncols && pass && st->nterms; c++) pass = !st->termed[c] || passes_still(st, r, c);
        if (!pass || (st->side_end >= 0 && no_side(st, r))) continue;
        b->n++;
        for (int c = 0; c < st->t->ncols; c++) {
            Value *v = &r->vals[c];
            if (c == st->t->ipk) {
                *v = v_int(r->rowid);
                continue;
            }
            if (!st->use[c] || v->type != VT_TEXT) continue;
            char *x = value_room(b, c, 8);
            memcpy(x, v->u.s, 8);
            v->u.s = x;
        }
    }
}

static void slot_begin(struct ColdStream *st, Slot *b) {
    b->st = st;
    b->rows = xcalloc(BLOCK, st->row_size);
    b->row = xmalloc(sizeof *b->row * BLOCK);
    for (size_t i = 0; i < BLOCK; i++) b->row[i] = (Row *)(void *)(b->rows + st->row_size * i);
    arena_init(&b->block, 64 * 1024);
}

static void slot_end(Slot *b) {
    if (!b->rows) return;
    for (PayChunk *c = b->pay, *next; c; c = next) {
        next = c->next;
        big_free(c, c->n);
    }
    arena_free(&b->block);
    free(b->row);
    free(b->rows);
}

/* BlockRead: the block'th BLOCK rows from st->ahead_from on. */
static bool read_ahead(void *ud, int slot, uint64_t block) {
    struct ColdStream *st = ud;
    Slot *b = &st->slot[slot];
    const uint64_t from = st->ahead_from + block * BLOCK;
    b->n = 0;
    arena_reset(&b->block);
    return bt_slice(st->pager, st->t->root, from, st->end - from < BLOCK ? st->end - from : BLOCK, stream_row, b);
}

/* A long way to go: other threads read ahead from here on. (Not at once: the
 * first rows may be all that is wanted.) */
static void begin_ahead(struct ColdStream *st) {
    enum { AFTER = 2 /* blocks */ };
    const uint64_t blocks = (st->end - st->next + BLOCK - 1) / BLOCK;
    const uint64_t threads = threads_alone || st->cover ? 1 : (uint64_t)threads_max();
    if (st->served != AFTER || threads < 2 || blocks < 2 * EACH) return;
    uint64_t n = threads - 1 < blocks / EACH ? threads - 1 : blocks / EACH;
    if (n > MOST_AHEAD) n = MOST_AHEAD;
    const int slots = 2 * (int)n + 4; /* (no more than fit into the caches) */
    for (int i = 1; i < slots; i++) slot_begin(st, &st->slot[i]);
    st->ahead_from = st->next;
    st->ahead = blocks_begin(0, blocks, slots, (int)n, read_ahead, st);
    st->db->reading++;
}

void cold_stream_rest(Table *to) {
    struct ColdStream *st = to->stream;
    if (!st || !st->ahead) return;
    blocks_end(st->ahead);
    st->ahead = NULL;
    st->next = st->end;
    st->db->reading--;
}

/* The next rows; none (to->rows.len 0): there are no more. */
static bool stream_block(Table *to) {
    struct ColdStream *st = to->stream;
    to->rows.len = 0;
    while (!to->rows.len && st->next < st->end) {
        Slot *b = &st->slot[0];
        const uint64_t want = st->end - st->next < BLOCK ? st->end - st->next : BLOCK;
        if (!st->ahead) begin_ahead(st);
        if (!st->cover) cold_charge(st->t, st->light ? want / 2 : want);
        if (st->ahead) {
            const int slot = blocks_next(st->ahead);
            if (slot < 0) return false;
            b = &st->slot[slot];
        } else {
            arena_reset(&b->block);
            b->n = 0;
            if (st->cover) cover_block(b, st->next, (size_t)want);
            else if (!bt_slice(st->pager, st->t->root, st->next, want, stream_row, b)) return false;
        }
        st->next += want;
        st->served++;
        memcpy(to->rows.items, b->row, sizeof *b->row * b->n);
        to->rows.len = b->n;
    }
    return true;
}

/* ORDER BY column DESC LIMIT k: k rows that are good, before the pass. */
typedef struct Cut {
    Scan *sc;
    struct ColdStream *st;
    Table *to;
    const Expr *where;
    int col;
    size_t k, have;
    Value *best; /* the greatest first */
} Cut;

/* Does r pass WHERE? */
static bool cut_passes(const Cut *c, const Row *r) {
    EvalCtx *ctx = c->sc->ctx;
    Value yes = v_int(1);
    ctx->row = r->vals;
    ctx->rowid = r->rowid;
    return !c->where || (eval_quiet(ctx, c->where, &yes) && value_truth(yes) == 1);
}

/* The rows [from, from + n) into the stand-in. */
static bool cut_rows(const Cut *c, uint64_t from, uint64_t n) {
    c->st->next = from;
    c->st->end = from + n;
    c->st->served = 0; /* (no pass yet) */
    return stream_block(c->to);
}

/* The best of these rows, as many as there are. */
static void cut_take(Cut *c) {
    Arena *a = c->sc->ctx->arena;
    for (size_t i = c->to->rows.len; i-- > 0;) { /* (the last one first: the others are not as good then) */
        const Row *r = c->to->rows.items[i];
        const Value v = r->vals[c->col];
        if (v.type == VT_NULL || (c->have == c->k && value_compare(v, c->best[c->k - 1]) <= 0)) continue;
        size_t at = 0;
        for (size_t hi = c->have; at < hi;) {
            const size_t mid = (at + hi) / 2;
            if (value_compare(v, c->best[mid]) > 0) hi = mid;
            else at = mid + 1;
        }
        if (!cut_passes(c, r)) continue;
        if (c->have < c->k) c->have++;
        memmove(c->best + at + 1, c->best + at, sizeof *c->best * (c->have - 1 - at));
        c->best[at] = value_copy(a, v);
    }
}

/* Is a row among the few from `at` on that passes and is as good as *best?
 * It is that now. */
static bool cut_better(const Cut *c, uint64_t at, Value *best, bool *ok) {
    enum { FEW = 8 };
    bool better = false;
    *ok = *ok && cut_rows(c, at, FEW);
    for (size_t i = 0; *ok && i < c->to->rows.len; i++) {
        const Row *r = c->to->rows.items[i];
        const Value v = r->vals[c->col];
        if (v.type == VT_NULL || (best->type != VT_NULL && value_compare(v, *best) < 0) || !cut_passes(c, r)) continue;
        *best = value_copy(c->sc->ctx->arena, v);
        better = true;
    }
    return better;
}

/* Where the best rows are likely to end, if the last ones do not pass (the page
 * before a date): as if they lay in their order, tried here and there. 0: not found. */
static uint64_t cut_place(const Cut *c, uint64_t end, bool *ok) {
    enum { PLACES = 32 };
    const uint64_t apart = end / PLACES;
    Value best = v_null();
    uint64_t lo = 0, hi = 0;
    for (uint64_t i = 0; i < PLACES && *ok; i++) {
        if (cut_better(c, i * apart, &best, ok)) lo = i * apart, hi = lo + apart;
    }
    if (hi > end) hi = end;
    while (*ok && hi > lo + BLOCK / 4) {
        const uint64_t mid = lo + (hi - lo) / 2;
        if (cut_better(c, mid, &best, ok)) lo = mid;
        else hi = mid;
    }
    return hi;
}

/* The k best of the last rows are a bound for all others, one more term. (The
 * newest rows, wanted most often, come last: each before them would be one of
 * the best so far.) */
static bool cut_by_last(Scan *sc, struct ColdStream *st, Table *to, const Expr *where) {
    enum { MOST = 4096 };
    const size_t k = sc->first_rows > 0 && sc->first_rows <= MOST ? (size_t)sc->first_rows : 0, blocks = 1 + 4 * k / BLOCK;
    const uint64_t end = st->end;
    const int col = sc->order_by;
    if (!k || !sc->last_rows || sc->order_rowid || sc->order_coll || col < 0 || col >= to->ncols || !st->use[col] || st->nterms == TERMS || st->next || end < 8 * blocks * BLOCK) return true;
    const EvalCtx was = *sc->ctx;
    const uint64_t cost = __atomic_load_n(&st->t->cold_work, __ATOMIC_RELAXED);
    Cut c = {.sc = sc, .st = st, .to = to, .where = where, .col = col, .k = k, .best = arena_alloc_raw(sc->ctx->arena, sizeof(Value) * (k + 1))};
    uint64_t top = end;
    bool ok = true;
    for (size_t b = 1; b <= blocks && ok && top >= b * BLOCK; b++) {
        ok = cut_rows(&c, top - b * BLOCK, BLOCK);
        if (ok) cut_take(&c);
        if (!ok || c.have || b > 1 || top < end || !where) continue;
        top = cut_place(&c, end, &ok);
        b = 0;
    }
    st->end = end;
    st->served = 0;
    __atomic_store_n(&st->t->cold_work, cost, __ATOMIC_RELAXED); /* (they come again) */
    *sc->ctx = was;
    if (ok && c.have == k) {
        st->term[st->nterms++] = (NumTerm){.col = col, .op = OP_GE, .k = c.best[k - 1]};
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
    Db *db = sc->ctx->db;
    st->db = db;
    st->pager = db->pager;
    slot_begin(st, &st->slot[0]);
    rows_reserve(to, BLOCK);
    if (sc->any_order && !from && n == t->root_rows && sc->first_rows < 0) {
        const int once = once_does(sc, s, to->ipk);
        st->cover = cold_cover_open(db, t, st->use, once);
        sc->counted = once == 2 && st->cover;
        if (once == 2 && !st->cover) st->cover = cold_cover_open(db, t, st->use, 0);
    }
    if (st->cover) {
        st->end = cold_cover_count(st->cover);
        cold_charge(t, (n + st->end) / 16);
        sc->nrun = cold_cover_sorted(st->cover, sc->run_cols);
        plan_note(db, "SCAN %s USING COVERING %s", sc->sl->src[0].name, cold_cover_name(st->cover));
    } else {
        sc->nrun = labels_sorted(to, sc->run_cols, 2);
        if (!cut_by_last(sc, st, to, s->where)) return false;
    }
    return stream_block(to);
}

void cold_stream_end(Table *to) {
    struct ColdStream *st = to->stream;
    if (!st) return;
    cold_stream_rest(to);
    to->stream = NULL;
    to->rows.len = 0; /* (they are not rows of its own) */
    for (int i = 0; i < SLOTS; i++) slot_end(&st->slot[i]);
    cold_cover_free(st->cover);
    free(st->use);
    free(st->termed);
    free(st);
}

void cold_stream_anew(Table *to) {
    const struct ColdStream *st = to->stream;
    if (!to->origin || !st) return;
#ifdef FROM_FEW_ROWS
    if (!st->passed && st->served > 1) die("a scan begins among the rows that another one reads from the file");
#endif
    if (!st->passed) return;
    cold_stream_end(to);
    to->cold_work = 0;
    rows_free(to);
    table_touch(to);
}

size_t cold_stream_alike(const Table *to, int64_t rowid) { return (size_t)cold_cover_alike(to->stream->cover, rowid); }

bool cold_stream_by_rowid(const Table *to) { return !to->stream || !to->stream->cover; }

bool cold_next(Scan *sc, bool *ok) {
    Table *to = sc->sl->src[0].t;
    if (stream_block(to)) {
        to->stream->passed = !to->rows.len;
        return to->rows.len > 0;
    }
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
