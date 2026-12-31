#include "xvals.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#include "cacheset.h"
#include "colindex.h"
#include "exec_int.h"
#include "func_json.h"
#include "rowmem.h"
#include "rows.h"
#include "textutil.h"
#include "util.h"
#include "xindex.h"

/* Up to so many rows a value table is made for the first lookup. */
#ifndef XVALS_EAGER /* (small in tests of what larger tables do: tools/small_limits.sh) */
#define XVALS_EAGER 4096
#endif

typedef struct XVals {
    struct XVals *next;
    uint64_t seq;
    Table *v;            /* the value table: rows [0, v->rows.len) of the table (NULL: none) */
    Row *none;           /* the row of all rows a partial index does not hold (one reference is this list's) */
    uint64_t version;    /* of the table: v holds its rows but for those noted, and appended ones */
    uint64_t ready;      /* … and v lacks nothing at this version (written last) */
    uint64_t failed;     /* an item could not be computed for some row at this version */
    uint32_t *redo;      /* rows whose values are to be computed again, ascending */
    size_t nredo;
    uint32_t numbers, texts; /* items (a bit each; the last for all from 31 on) that had such a value in some row */
    bool *reads;         /* per column of the table: the items or the WHERE read it */
    int ncols;
    uint64_t wanted_at;
    int wants;
    bool built;          /* it was made once */
    bool partial;        /* v's first column tells whether the index holds the row */
} XVals;

/* What changes a value table that another thread may be cloning the table
 * of (a writer starts from the version that readers read). */
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;

static void lock(void) { if (rows_threaded) pthread_mutex_lock(&mu); }
static void unlock(void) { if (rows_threaded) pthread_mutex_unlock(&mu); }

static XVals *node_of(const Table *t, uint64_t seq) {
    XVals *x = __atomic_load_n(&t->xvals, __ATOMIC_ACQUIRE);
    while (x && x->seq != seq) x = x->next;
    return x;
}

static void let_go(XVals *x) {
    if (x->v) table_free(x->v);
    if (x->none) row_unref(x->none);
    free(x->redo);
    x->v = NULL;
    x->none = NULL;
    x->redo = NULL;
    x->nredo = 0;
}

void xvals_free(XVals *first) {
    for (XVals *x = first, *next; x; x = next) {
        next = x->next;
        let_go(x);
        free(x->reads);
        free(x);
    }
}

/* ---- the indexes, bound ---- */

typedef struct BoundPaths {
    struct BoundPaths *next;
    const Table *t;
    uint64_t seq;
    int n;
    XPath p[];
} BoundPaths;

static void note_reads(const Expr *e, bool *set) {
    if (!e) return;
    if (e->kind == EX_COLUMN && e->depth == 0 && e->col >= 0) set[e->col] = true;
    note_reads(e->a, set);
    note_reads(e->b, set);
    note_reads(e->c, set);
    for (int i = 0; i < e->nargs; i++) note_reads(e->args[i], set);
}

static Expr *column_expr(Arena *a, const Table *t, int col, int coll) {
    Expr *e = arena_alloc(a, sizeof *e);
    e->kind = EX_COLUMN;
    e->name = t->cols[col].name;
    e->col = col;
    e->aff = col_cmp_aff(t, col);
    e->coll = coll;
    return e;
}

/* p, a partial index, as a key if its items are columns. */
static void as_key(Arena *a, XPath *p) {
    int *cols = arena_alloc(a, sizeof *cols * (size_t)p->n);
    for (int i = 0; i < p->n; i++) {
        if (p->e[i]->kind != EX_COLUMN || p->e[i]->col < 0) return;
        cols[i] = p->e[i]->col;
    }
    p->plain = (TableKey){.cols = cols, .colls = p->coll, .desc = p->desc, .n = p->n, .name = p->x->name, .sql = p->x->sql, .seq = p->x->seq};
}

/* Index x or k of t, bound in a. */
static bool path_bind(Arena *a, Table *t, const XIndex *x, const TableKey *k, XPath *p) {
    memset(p, 0, sizeof *p);
    p->x = x;
    p->key = k;
    if (x) {
        DbError err = {0};
        XKey b;
        if (!xindex_bind(a, t, x, &b, &err)) return false;
        p->seq = x->seq;
        p->name = x->name;
        p->unique = x->unique;
        p->n = b.n;
        p->e = b.exprs;
        p->coll = b.colls;
        p->desc = b.desc;
        p->where = b.where;
        for (int i = 0; i < p->n; i++) {
            while (p->e[i]->kind == EX_COLLATE) p->e[i] = p->e[i]->a; /* (coll says it) */
        }
        if (p->where) as_key(a, p);
    } else {
        p->seq = k->seq;
        p->name = k->name;
        p->n = k->n;
        p->e = arena_alloc(a, sizeof *p->e * (size_t)k->n);
        p->coll = arena_alloc(a, sizeof *p->coll * (size_t)k->n);
        for (int i = 0; i < k->n; i++) {
            if (k->cols[i] < 0) return false;
            p->coll[i] = key_coll(t, k, i);
            p->e[i] = column_expr(a, t, k->cols[i], p->coll[i]);
        }
    }
    const int nv = xpath_col(p, p->n);
    p->over.n = nv;
    p->over.cols = arena_alloc(a, sizeof(int) * (size_t)nv);
    for (int i = 0; i < nv; i++) p->over.cols[i] = i;
    bool *set = arena_alloc(a, (size_t)t->ncols + 1);
    for (int i = 0; i < p->n; i++) note_reads(p->e[i], set);
    note_reads(p->where, set);
    p->reads = arena_alloc(a, sizeof(int) * (size_t)(t->ncols + 1));
    for (int c = 0; c < t->ncols; c++) {
        if (set[c]) p->reads[p->nreads++] = c;
    }
    return true;
}

static bool collated(const Table *t, const TableKey *k) {
    for (int i = 0; i < k->n; i++) {
        if (key_coll(t, k, i)) return true;
    }
    return false;
}

const XPath *xpaths_of(Db *db, Table *t, int *n) {
    *n = 0;
    size_t m = t->xindexes.len;
    for (size_t i = 0; i < t->keys.len; i++) m += collated(t, &t->keys.items[i]);
    for (size_t i = 0; i < t->indexes.len; i++) m += collated(t, &t->indexes.items[i]);
    if (!m || t->auto_index || t->stream || t->gen || t->fts || !db) return NULL;
    for (BoundPaths *b = db->xpaths; b; b = b->next) {
        if (b->t != t || b->seq != t->seq) continue;
        *n = b->n;
        return b->p;
    }
    NameProbe *probe = name_probe; /* (what these texts name are no places in the one that a rename looks at) */
    name_probe = NULL;
    BoundPaths *b = arena_alloc(&db->stmt_arena, sizeof *b + sizeof(XPath) * m);
    b->t = t;
    b->seq = t->seq;
    for (size_t i = 0; i < t->keys.len; i++) {
        if (!collated(t, &t->keys.items[i]) || !path_bind(&db->stmt_arena, t, NULL, &t->keys.items[i], &b->p[b->n])) continue;
        b->p[b->n++].unique = true;
    }
    for (size_t i = 0; i < t->indexes.len; i++) {
        if (collated(t, &t->indexes.items[i])) b->n += path_bind(&db->stmt_arena, t, NULL, &t->indexes.items[i], &b->p[b->n]);
    }
    for (size_t i = 0; i < t->xindexes.len; i++) b->n += path_bind(&db->stmt_arena, t, &t->xindexes.items[i], NULL, &b->p[b->n]);
    name_probe = probe;
    b->next = db->xpaths;
    db->xpaths = b;
    *n = b->n;
    return b->p;
}

bool xpath_has(Db *db, Table *t, int c, bool anywhere) {
    int n = 0;
    const XPath *x = t->xindexes.len ? xpaths_of(db, t, &n) : NULL;
    for (int i = 0; i < n; i++) {
        for (int j = 0; x[i].x && j < (anywhere ? x[i].n : 1); j++) {
            if (x[i].e[j]->kind == EX_COLUMN && x[i].e[j]->col == c) return true;
        }
    }
    return false;
}

bool xpath_same(const Expr *e, const Expr *item, int base) {
    if (!e || !item) return e == item;
    if (e->kind != item->kind) return false;
    if (e->kind == EX_COLUMN) return e->depth == 0 && item->col >= 0 && e->col == item->col + base;
    if (e->op != item->op || e->negated != item->negated || e->glob != item->glob || e->cast_aff != item->cast_aff || e->coll != item->coll ||
        e->nargs != item->nargs || e->distinct != item->distinct || e->star_arg != item->star_arg || e->fdef != item->fdef || e->rown != item->rown ||
        e->sub || item->sub || e->win || item->win || e->agg_out || e->nagg_order || item->nagg_order || e->kind == EX_MATCH || e->kind == EX_FTS_AUX) {
        return false;
    }
    if (e->kind == EX_LOOKUP && !dim_same(e->dim, item->dim)) return false;
    if (e->kind == EX_LITERAL) return e->lit.type == item->lit.type && value_compare(e->lit, item->lit) == 0;
    if (e->kind == EX_FUNC && !e->fdef) return false;
    if (e->kind == EX_CAST && (!e->name != !item->name || (e->name && ascii_casecmp_n(e->name, strlen(e->name), item->name, strlen(item->name)) != 0))) return false;
    if (!xpath_same(e->a, item->a, base) || !xpath_same(e->b, item->b, base) || !xpath_same(e->c, item->c, base)) return false;
    for (int i = 0; i < e->nargs; i++) {
        if (!xpath_same(e->args[i], item->args[i], base)) return false;
    }
    return true;
}

/* ---- computing values ---- */

/* The index bound once more in an arena of its own, so what the values of
 * many rows leave behind can go every few thousand rows. (The marks of
 * JSON texts are kept by address: those of the running statement are put
 * aside.) */
typedef struct {
    Db *db;
    Table *t;
    const XPath *of;
    Arena a;
    XPath p;
    EvalCtx ctx;
    DbError err;
    Value *vals;
    int left;        /* rows until the arena is emptied */
    JsonMarks marks;
    RowBulk bulk;
} Maker;

enum { ROUND = 4096 };

static void maker_start(Maker *m, Db *db, Table *t, const XPath *p) {
    memset(m, 0, sizeof *m);
    m->db = db;
    m->t = t;
    m->of = p;
    arena_init(&m->a, 64 * 1024);
    json_marks_push(&m->marks);
}

static void maker_end(Maker *m) {
    row_bulk_end(&m->bulk);
    json_marks_pop(&m->marks);
    arena_free(&m->a);
}

/* The row of v for row r of the table; NULL: it cannot be computed. */
static Row *make_row(Maker *m, XVals *x, Table *v, const Row *r, bool bulk) {
    if (m->left-- <= 0) {
        arena_reset(&m->a);
        json_statement_start();
        if (!path_bind(&m->a, m->t, m->of->x, m->of->key, &m->p)) return NULL;
        eval_ctx_for(&m->ctx, m->db, NULL, &m->err);
        m->ctx.arena = &m->a;
        m->vals = arena_alloc(&m->a, sizeof(Value) * (size_t)v->ncols);
        m->left = ROUND;
    }
    m->ctx.row = r->vals;
    m->ctx.rowid = r->rowid;
    if (m->p.where) {
        bool yes;
        if (!eval_test(&m->ctx, m->p.where, false, &yes)) return NULL;
        if (!yes) {
            if (!x->none) {
                for (int i = 0; i < v->ncols; i++) m->vals[i] = v_null();
                x->none = row_new(v, m->vals, 0);
            }
            row_ref(x->none);
            return x->none;
        }
        m->vals[0] = v_int(1);
    }
    for (int i = 0; i < m->p.n; i++) {
        Value *val = &m->vals[xpath_col(&m->p, i)];
        if (!eval_expr(&m->ctx, m->p.e[i], val)) return NULL;
        *val = value_coll_key(&m->a, *val, m->p.coll[i]);
        const uint32_t bit = 1u << (i < 31 ? i : 31);
        if (val->type == VT_INT || val->type == VT_REAL) x->numbers |= bit;
        else if (val->type == VT_TEXT) x->texts |= bit;
    }
    return row_new_bulk(bulk ? &m->bulk : NULL, v, m->vals, r->rowid);
}

static Table *value_table(const XPath *p) {
    Table *v = table_new("index values");
    for (int i = 0; i < p->over.n; i++) table_add_column(v, "", "");
    TableKey k = {.n = p->over.n, .cols = xmalloc(sizeof(int) * (size_t)p->over.n)};
    memcpy(k.cols, p->over.cols, sizeof(int) * (size_t)p->over.n);
    vec_push(&v->indexes, k);
    return v;
}

/* The rows v does not have yet; false if one cannot be computed. */
static bool append_missing(Maker *m, XVals *x, Table *v) {
    const Table *t = m->t;
    const bool many = t->rows.len - v->rows.len > 1024;
    if (many) rows_reserve(v, t->rows.len);
    for (size_t r = v->rows.len; r < t->rows.len; r++) {
        Row *row = make_row(m, x, v, t->rows.items[r], many);
        if (!row) return false;
        rows_push(v, row);
        const uint64_t v0 = v->version;
        table_touch_grown(v, 1);
        if (v->colidx) colidx_carry(v, v0);
    }
    return true;
}

/* The rows noted computed again. */
static bool redo(Maker *m, XVals *x) {
    Table *v = x->v;
    if (!x->nredo) return true;
    size_t *pos = xmalloc(sizeof *pos * x->nredo), n = 0;
    Row **fresh = xmalloc(sizeof *fresh * x->nredo);
    bool ok = true;
    for (size_t i = 0; i < x->nredo && ok; i++) {
        Row *row = make_row(m, x, v, m->t->rows.items[x->redo[i]], false), *old = v->rows.items[x->redo[i]];
        if (!row) {
            ok = false;
        } else if (row == old) { /* (not in the index, before and now) */
            row_unref(row);
        } else {
            pos[n] = x->redo[i];
            fresh[n++] = row;
        }
    }
    if (n) rows_writable(v);
    for (size_t i = 0; i < n; i++) {
        rows_gone(v, v->rows.items[pos[i]]);
        rows_put(v, fresh[i]);
        v->rows.items[pos[i]] = fresh[i];
    }
    if (n) {
        const uint64_t v0 = v->version;
        table_touch_ordered(v);
        colidx_changed(v, v0, NULL, pos, fresh, n);
    }
    free(pos);
    free(fresh);
    free(x->redo);
    x->redo = NULL;
    x->nredo = 0;
    return ok;
}

static void read_columns(XVals *x, const Table *t, const XPath *p) {
    free(x->reads);
    x->ncols = t->ncols;
    x->reads = xcalloc((size_t)t->ncols + 1, 1);
    for (int i = 0; i < p->nreads; i++) x->reads[p->reads[i]] = true;
}

/* x's value table made anew. (Nobody looks at it before it is there:
 * without the lock, as it may take long.) */
static bool make(Maker *m, XVals *x) {
    XVals fresh = {.v = value_table(m->of)};
    const bool ok = append_missing(m, &fresh, fresh.v);
    if (ok) colidx_make(fresh.v, &fresh.v->indexes.items[0]);
    lock();
    let_go(x);
    if (ok) {
        x->v = fresh.v;
        x->none = fresh.none;
        x->numbers = fresh.numbers;
        x->texts = fresh.texts;
        x->partial = m->of->where != NULL;
        read_columns(x, m->t, m->of);
        x->version = m->t->version;
    }
    unlock();
    if (!ok) let_go(&fresh);
    return ok;
}

static XVals *new_node(Table *t, const XPath *p) {
    XVals *x = xcalloc(1, sizeof *x);
    x->seq = p->seq;
    x->version = x->ready = x->failed = UINT64_MAX;
    read_columns(x, t, p);
    x->next = t->xvals;
    __atomic_store_n(&t->xvals, x, __ATOMIC_RELEASE);
    return x;
}

/* Is a value table worth making now (as colindex.c make_index)? */
static bool pays(const Table *t, XVals *x) {
    const bool again = x->wanted_at == t->version;
    x->wanted_at = t->version;
    if (t->rows.len > XVALS_EAGER && !again && ++x->wants < (x->built ? 16 : 2)) return false;
    x->wants = 0;
    x->built = true;
    return true;
}

Table *xvals_table(Db *db, Table *t, const XPath *p) {
    if (!t->rows.len || t->rows.len > UINT32_MAX || t->origin) return NULL;
    XVals *x = node_of(t, p->seq);
    if (x && __atomic_load_n(&x->ready, __ATOMIC_ACQUIRE) == t->version) return x->v;
    CacheSet *cs = rows_threaded ? cacheset_share(t) : NULL;
    if (cs) cache_build_lock(cs);
    x = node_of(t, p->seq);
    if (!x) x = new_node(t, p);
    bool ok = x->ready == t->version;
    if (!ok && x->failed != t->version) {
        const bool have = x->v && x->version == t->version && x->v->rows.len <= t->rows.len;
        if (have || pays(t, x)) {
            Maker m;
            maker_start(&m, db, t, p);
            if (have) {
                lock();
                ok = redo(&m, x) && append_missing(&m, x, x->v);
                if (!ok) let_go(x);
                unlock();
            } else {
                ok = make(&m, x);
            }
            maker_end(&m);
            if (ok && !have && t->uid && t->rows.len >= LARGE_TABLE_ROWS) colidx_note_made(); /* (it is stored then) */
            if (ok) __atomic_store_n(&x->ready, t->version, __ATOMIC_RELEASE);
            else x->failed = t->version;
        }
    }
    if (cs) cache_build_unlock(cs);
    cacheset_release(cs);
    return ok ? x->v : NULL;
}

bool xvals_have(const Table *t, const XPath *p, int i, int kinds) {
    const XVals *x = node_of(t, p->seq);
    const uint32_t bit = 1u << (i < 31 ? i : 31);
    return !x || ((kinds & XV_NUMBERS) && (x->numbers & bit)) || ((kinds & XV_TEXTS) && (x->texts & bit));
}

const Table *xvals_ready(const Table *t, uint64_t seq, bool *partial) {
    const XVals *x = node_of(t, seq);
    if (!x || __atomic_load_n(&x->ready, __ATOMIC_ACQUIRE) != t->version) return NULL;
    *partial = x->partial;
    return x->v;
}

/* ---- following the table ---- */

void xvals_changed(Table *t, uint64_t v_start, const bool *cols, const size_t *pos, Row *const *fresh, size_t n) {
    for (XVals *x = t->xvals; x; x = x->next) {
        if (!x->v || x->version != v_start) continue;
        bool read = !cols;
        for (int c = 0; c < x->ncols && cols && !read; c++) read = cols[c] && x->reads[c];
        const bool ready = x->ready == v_start;
        x->version = t->version;
        if (!read) {
            if (ready) x->ready = t->version;
            continue;
        }
        if (x->nredo + n > 1024 + t->rows.len / 8) { /* (made anew then) */
            let_go(x);
            continue;
        }
        x->redo = xrealloc(x->redo, sizeof *x->redo * (x->nredo + n + 1));
        for (size_t i = 0; i < n; i++) {
            if (fresh[i] && pos[i] < x->v->rows.len) x->redo[x->nredo++] = (uint32_t)pos[i];
        }
        u32_sort(x->redo, x->nredo);
        size_t m = 0;
        for (size_t i = 0; i < x->nredo; i++) {
            if (!m || x->redo[i] != x->redo[m - 1]) x->redo[m++] = x->redo[i];
        }
        x->nredo = m;
    }
}

void xvals_deleted(Table *t, uint64_t v_start, size_t old_len, const size_t *pos, size_t n) {
    for (XVals *x = t->xvals; x; x = x->next) {
        Table *v = x->v;
        if (!v || x->version != v_start || v->rows.len > old_len) continue;
        const bool ready = x->ready == v_start;
        const size_t len = v->rows.len;
        size_t m = 0, o = 0, r = 0, k = 0, j = 0;
        while (m < n && pos[m] < len) m++; /* (the others were appended since) */
        if (m) rows_writable(v);
        for (size_t i = 0; i <= m && m; i++) { /* the rows between two deleted ones at once */
            const size_t end = i < m ? pos[i] : len;
            if (o != r) memmove(v->rows.items + o, v->rows.items + r, sizeof(Row *) * (end - r));
            o += end - r;
            r = end + 1;
            if (i < m) rows_gone(v, v->rows.items[end]);
        }
        if (m) {
            const uint64_t v0 = v->version;
            v->rows.len = o;
            table_touch_ordered(v);
            colidx_deleted(v, v0, len, pos, m);
        }
        for (size_t i = 0; i < x->nredo; i++) { /* numbered as now */
            while (k < m && pos[k] < x->redo[i]) k++;
            if (k < m && pos[k] == x->redo[i]) continue;
            x->redo[j++] = x->redo[i] - (uint32_t)k;
        }
        x->nredo = j;
        x->version = t->version;
        if (ready) x->ready = t->version;
    }
}

void xvals_carry(Table *t, uint64_t v0) {
    for (XVals *x = t->xvals; x; x = x->next) {
        if (x->version == v0) x->version = t->version;
        if (x->ready == v0 && x->v && x->v->rows.len == t->rows.len) x->ready = t->version;
    }
}

void xvals_clone(Table *c, const Table *t) {
    if (!__atomic_load_n(&t->xvals, __ATOMIC_ACQUIRE)) return;
    lock();
    struct XVals **tail = &c->xvals;
    for (const XVals *x = __atomic_load_n(&t->xvals, __ATOMIC_ACQUIRE); x; x = x->next) {
        XVals *n = xcalloc(1, sizeof *n);
        *n = (XVals){.seq = x->seq, .version = UINT64_MAX, .ready = UINT64_MAX, .failed = UINT64_MAX, .ncols = x->ncols, .built = true, .partial = x->partial};
        n->reads = xmalloc((size_t)x->ncols + 1);
        memcpy(n->reads, x->reads, (size_t)x->ncols + 1);
        if (x->v && x->version == t->version) {
            n->v = table_clone(x->v);
            n->none = x->none;
            n->numbers = x->numbers;
            n->texts = x->texts;
            if (n->none) row_ref(n->none);
            n->redo = xmalloc(sizeof *n->redo * (x->nredo + 1));
            if (x->nredo) memcpy(n->redo, x->redo, sizeof *n->redo * x->nredo);
            n->nredo = x->nredo;
            n->version = c->version;
            if (!n->nredo && n->v->rows.len == c->rows.len) n->ready = c->version;
        }
        *tail = n;
        tail = &n->next;
    }
    unlock();
}

void xvals_drop(Table *t, uint64_t seq) {
    for (XVals **at = &t->xvals; *at; at = &(*at)->next) {
        if ((*at)->seq != seq) continue;
        XVals *x = *at;
        *at = x->next;
        x->next = NULL;
        xvals_free(x);
        return;
    }
}
