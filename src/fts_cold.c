/* Keyword search in tables that were not read: see fts_cold.h. */
#include "fts_cold.h"

#include <stdlib.h>
#include <string.h>

#include "bigmem.h"
#include "btree.h"
#include "catrec.h"
#include "cold_int.h"
#include "fts.h"
#include "fts_file.h"
#include "fts_index_int.h"
#include "fts_match.h"
#include "rows.h"
#include "store.h"

/* Queries that need the words' places build each candidate row from all
 * loaded words. */
enum { WORDS_FOR_PLACES = 64 };

/* A loaded word's places in the row of each of its entries: start (of
 * p->n + 1); entries of changed rows have none (their words are in over). */
typedef struct WordPlaces {
    FtsWord w; /* (key: NULL) */
    uint32_t *start, *place;
} WordPlaces;

struct FtsCold {
    const FtsFile *f;
    int64_t nrow;       /* rows of the table */
    uint64_t *dead;     /* a bit per row of the file: deleted or changed since */
    size_t ndead;
    Table *over_t;      /* the rows changed since, */
    const FtsIndex *over; /* and their index; NULL: none */
    VEC(WordPlaces) words; /* by term id */
    VEC(char *) prefixes;  /* loaded ones */
    VEC(uint64_t) pairs;   /* loaded ones: a << 32 | b */
    /* the row whose words were asked for last */
    size_t row, row_words;
    uint32_t *ids, *start;
    size_t cap;
    bool failed;        /* the file's bytes made no sense */
};

static bool is_dead(const FtsCold *c, size_t r) { return c->dead && (c->dead[r >> 6] >> (r & 63)) & 1; }

size_t fts_cold_nslots(const FtsIndex *ix) {
    return ix->cold->f->nrows + (ix->cold->over ? fts_index_nslots(ix->cold->over) : 0);
}

bool fts_cold_live(const FtsIndex *ix, size_t r) { return r >= ix->cold->f->nrows || !is_dead(ix->cold, r); }

int64_t fts_cold_nrows(const FtsIndex *ix) { return ix->cold->nrow; }

size_t fts_cold_row_len(const FtsIndex *ix, size_t r) {
    const FtsCold *c = ix->cold;
    return r < c->f->nrows ? c->f->len[r] : fts_index_row_len(c->over, r - c->f->nrows);
}

void fts_cold_free(FtsIndex *ix) {
    FtsCold *c = ix->cold;
    if (!c) return;
    for (size_t i = 0; i < c->words.len; i++) {
        free(c->words.items[i].start);
        free(c->words.items[i].place);
    }
    vec_free(&c->words);
    for (size_t i = 0; i < c->prefixes.len; i++) free(c->prefixes.items[i]);
    vec_free(&c->prefixes);
    vec_free(&c->pairs);
    if (c->over_t) table_free(c->over_t);
    free(c->dead);
    free(c->ids);
    free(c->start);
    free(c);
    ix->cold = NULL;
}

/* ---- words ---- */

/* The word key as a term of ix: its rows in the file (word no) without the
 * dead ones, then those among the changed rows. */
static void add_word(FtsIndex *ix, const char *key, size_t len, FtsWord *w) {
    FtsCold *c = ix->cold;
    void *v;
    const Posting *o = c->over && hm_get(&c->over->terms, key, len, &v) ? v : NULL;
    const uint32_t most = (w ? w->rows : 0) + (o ? o->n : 0);
    Posting *p = xcalloc(1, sizeof *p + len + 1);
    memcpy(p->key, key, len);
    p->len = (uint32_t)len;
    p->cap = most + 1;
    p->pos = xmalloc(sizeof *p->pos * p->cap);
    p->tf = xmalloc(sizeof *p->tf * p->cap);
    if (w && !fts_file_rows(c->f, w, p->pos, p->tf)) c->failed = true;
    else if (w) p->n = w->rows;
    if (c->dead) {
        uint32_t n = 0;
        for (uint32_t i = 0; i < p->n; i++) {
            p->pos[n] = p->pos[i], p->tf[n] = p->tf[i];
            n += !is_dead(c, p->pos[i]);
        }
        p->n = n;
    }
    for (uint32_t i = 0; o && i < o->n; i++) {
        p->pos[p->n] = c->f->nrows + o->pos[i];
        p->tf[p->n++] = o->tf[i];
    }
    p->id = (uint32_t)ix->byid.len;
    hm_put(&ix->terms, key, len, p);
    vec_push(&ix->byid, p);
    vec_push(&c->words, ((WordPlaces){.w = w ? *w : (FtsWord){0}}));
    c->words.items[p->id].w.key = NULL;
    free(ix->sorted); /* (made again when a prefix is asked for) */
    ix->sorted = NULL;
    ix->nsorted = 0;
}

static bool begins(const char *word, size_t n, const char *with, size_t len) { return n >= len && memcmp(word, with, len) == 0; }

/* All words beginning with word[0 … len). */
static void need_prefix(FtsIndex *ix, const char *word, size_t len) {
    FtsCold *c = ix->cold;
    for (size_t i = 0; i < c->prefixes.len; i++) {
        if (begins(word, len, c->prefixes.items[i], strlen(c->prefixes.items[i]))) return;
    }
    if (!memchr(word, 0, len)) vec_push(&c->prefixes, xstrndup(word, len));
    uint32_t no;
    void *v;
    if (!fts_file_find(c->f, word, len, &no)) c->failed = true;
    for (; !c->failed && no < c->f->nterms; no++) {
        FtsWord w;
        if (!fts_file_word(c->f, no, &w)) {
            c->failed = true;
            break;
        }
        const bool more = begins(w.key, w.len, word, len);
        if (more && !hm_get(&ix->terms, w.key, w.len, &v)) add_word(ix, w.key, w.len, &w);
        free(w.key);
        if (!more) break;
    }
    for (size_t i = 0; c->over && i < c->over->byid.len; i++) {
        const Posting *p = c->over->byid.items[i];
        if (p->n && begins(p->key, p->len, word, len) && !hm_get(&ix->terms, p->key, p->len, &v)) add_word(ix, p->key, p->len, NULL);
    }
}

void fts_cold_need(FtsIndex *ix, const char *word, size_t len, bool prefix) {
    FtsCold *c = ix->cold;
    void *v;
    if (c->failed) return;
    if (prefix) {
        need_prefix(ix, word, len);
        return;
    }
    if (hm_get(&ix->terms, word, len, &v)) return;
    uint32_t no;
    FtsWord w;
    bool there = false;
    if (!fts_file_find(c->f, word, len, &no) || (no < c->f->nterms && !fts_file_word(c->f, no, &w))) {
        c->failed = true;
        return;
    }
    if (no < c->f->nterms) {
        there = w.len == len && memcmp(w.key, word, len) == 0;
        free(w.key);
    }
    if (there || (c->over && hm_get(&c->over->terms, word, len, &v))) add_word(ix, word, len, there ? &w : NULL);
}

/* ---- a row's words ---- */

/* The places of word id in the rows of its entries. */
static bool places(const FtsIndex *ix, uint32_t id) {
    FtsCold *c = ix->cold;
    WordPlaces *x = &c->words.items[id];
    const Posting *p = ix->byid.items[id];
    if (x->start) return true;
    const FtsWord *w = &x->w;
    uint32_t *rows = xmalloc(sizeof *rows * ((size_t)w->rows + 1)), *first = xmalloc(sizeof *first * ((size_t)w->rows + 2));
    uint16_t *often = xmalloc(sizeof *often * ((size_t)w->rows + 1));
    x->start = xcalloc((size_t)p->n + 1, sizeof *x->start);
    bool ok = !w->rows || (fts_file_rows(c->f, w, rows, often) && fts_file_places(c->f, w, often, first, &x->place));
    for (uint32_t i = 0, k = 0; i < w->rows && ok; i++) {
        if (!is_dead(c, rows[i])) x->start[k++] = first[i];
    }
    free(rows);
    free(first);
    free(often);
    if (!ok) c->failed = true;
    return ok;
}

/* How often a place of x is right before one of y, in the same column of
 * row r (both ascending). */
static uint32_t adjacent(const FtsFile *f, uint32_t r, const uint32_t *x, uint32_t nx, const uint32_t *y, uint32_t ny) {
    uint32_t found = 0;
    for (uint32_t i = 0, j = 0; i < nx; i++) {
        while (j < ny && y[j] <= x[i]) j++;
        if (j == ny) break;
        if (y[j] != x[i] + 1) continue;
        uint32_t begin = 0; /* … of the column y[j] is in */
        for (uint32_t c = 0; c < f->ncols && f->ncols > 1; c++) {
            const uint32_t end = begin + fts_file_len(f, r, c);
            if (y[j] < end) break;
            begin = end;
        }
        found += y[j] != begin;
    }
    return found;
}

/* The id word w of ix has in the changed rows' index. */
static uint32_t over_id(const FtsIndex *ix, uint32_t w) {
    void *v;
    const Posting *p = ix->byid.items[w];
    return hm_get(&ix->cold->over->terms, p->key, p->len, &v) ? ((const Posting *)v)->id : FQ_ID_NONE;
}

void fts_cold_need_pair(FtsIndex *ix, uint32_t a, uint32_t b) {
    FtsCold *c = ix->cold;
    const uint64_t pair = (uint64_t)a << 32 | b;
    for (size_t i = 0; i < c->pairs.len; i++) {
        if (c->pairs.items[i] == pair) return;
    }
    if (c->failed || !places(ix, a) || !places(ix, b)) return;
    const Posting *p = ix->byid.items[a], *q = ix->byid.items[b];
    const WordPlaces *x = &c->words.items[a], *y = &c->words.items[b];
    const uint32_t *more = NULL, base = c->f->nrows;
    const uint16_t *often = NULL;
    size_t nmore = 0;
    if (c->over) fts_index_pair_rows(c->over, over_id(ix, a), over_id(ix, b), &more, &often, &nmore);
    const size_t most = (p->n < q->n ? p->n : q->n) + nmore + 1;
    uint32_t *pos = xmalloc(sizeof *pos * most), n = 0;
    uint16_t *tf = xmalloc(sizeof *tf * most);
    for (uint32_t i = 0, j = 0; i < p->n && j < q->n && p->pos[i] < base;) {
        if (p->pos[i] != q->pos[j]) {
            const bool less = p->pos[i] < q->pos[j];
            i += less, j += !less;
            continue;
        }
        const uint32_t k = adjacent(c->f, p->pos[i], x->place + x->start[i], p->tf[i], y->place + y->start[j], q->tf[j]);
        if (k) pos[n] = p->pos[i], tf[n++] = (uint16_t)k;
        i++, j++;
    }
    for (size_t i = 0; i < nmore; i++) pos[n] = base + more[i], tf[n++] = often[i];
    fts_pair_put(ix, a, b, pos, tf, n);
    vec_push(&c->pairs, pair);
}

/* The entry of slot r in p, p->n if there is none. */
static uint32_t entry_of(const Posting *p, uint32_t r) {
    uint32_t lo = 0, hi = p->n;
    while (lo < hi) {
        const uint32_t mid = lo + (hi - lo) / 2;
        if (p->pos[mid] < r) lo = mid + 1;
        else hi = mid;
    }
    return lo < p->n && p->pos[lo] == r ? lo : p->n;
}

static void make_row(const FtsIndex *ix, size_t r) {
    FtsCold *c = ix->cold;
    const uint32_t base = c->f->nrows;
    const size_t n = fts_cold_row_len(ix, r);
    if (n > c->cap || !c->ids) {
        c->cap = 2 * n + 64;
        c->ids = xrealloc(c->ids, sizeof *c->ids * c->cap);
    }
    if (!c->start) c->start = xmalloc(sizeof *c->start * ((size_t)ix->ncols + 1));
    c->row = r;
    c->row_words = ix->byid.len;
    c->start[0] = 0;
    if (r >= base) {
        size_t o = 0;
        for (int k = 0; k < ix->ncols; k++) {
            size_t m;
            const uint32_t *id = fts_index_row_col(c->over, r - base, k, &m);
            for (size_t i = 0; i < m; i++) {
                const Posting *p = c->over->byid.items[id[i]];
                void *v;
                c->ids[o++] = hm_get(&ix->terms, p->key, p->len, &v) ? ((const Posting *)v)->id : FTS_OTHER;
            }
            c->start[k + 1] = (uint32_t)o;
        }
        return;
    }
    for (int k = 0; k < ix->ncols; k++) c->start[k + 1] = c->start[k] + fts_file_len(c->f, (uint32_t)r, (uint32_t)k);
    for (size_t i = 0; i < n; i++) c->ids[i] = FTS_OTHER;
    for (uint32_t id = 0; id < ix->byid.len; id++) {
        const Posting *p = ix->byid.items[id];
        const uint32_t e = entry_of(p, (uint32_t)r);
        if (e == p->n || !places(ix, id)) continue;
        const uint32_t *at = c->words.items[id].place + c->words.items[id].start[e];
        for (uint32_t i = 0; i < p->tf[e]; i++) {
            if (at[i] < n) c->ids[at[i]] = id;
            else c->failed = true;
        }
    }
}

const uint32_t *fts_cold_row_col(const FtsIndex *ix, size_t r, int col, size_t *n) {
    const FtsCold *c = ix->cold;
    if (!c->start || c->row != r || c->row_words != ix->byid.len) make_row(ix, r);
    *n = c->start[col + 1] - c->start[col];
    return c->ids + c->start[col];
}

/* ---- opening: what changed since the index was stored ---- */

typedef struct Since {
    FtsIndex *ix;
    Fill *fill;
    uint32_t next; /* the file's rows before it are looked at */
    int64_t lost;  /* words in dead rows */
} Since;

static void bury(Since *s, uint32_t to) {
    FtsCold *c = s->ix->cold;
    if (s->next < to && !c->dead) c->dead = xcalloc((size_t)c->f->nrows / 64 + 1, sizeof *c->dead);
    for (; s->next < to; s->next++) {
        c->dead[s->next >> 6] |= 1ull << (s->next & 63);
        c->ndead++;
        s->lost += c->f->len[s->next];
    }
}

/* A run of n rows that are as they were, the last one's rowid max. */
static bool kept(void *ud, uint64_t n, int64_t max) {
    Since *s = ud;
    const FtsFile *f = s->ix->cold->f;
    uint32_t end = f->nrows;
    int64_t last;
    if (!n) return true;
    if (n < f->nrows && !fts_file_rank(f, max, &end)) return false;
    if (n < f->nrows) end++;
    if (end > f->nrows || end < n || end - n < s->next || !fts_file_rowid(f, end - 1, &last) || last != max) return false;
    bury(s, end - (uint32_t)n);
    s->next = end;
    return true;
}

static bool new_row(void *ud, int64_t rowid, const uint8_t *data, uint32_t len) {
    return cold_fill_row(((Since *)ud)->fill, rowid, data, len);
}

/* db's FtsFile for the stored index e (kept: the data of a uid never
 * changes). */
static const FtsFile *file_of(Db *db, const DirEntry *e) {
    if (!db->fts_file || db->fts_file_uid != e->uid) {
        fts_file_free(db->fts_file);
        db->fts_file = fts_file_open(db->pager, e->root, (uint64_t)e->last_rowid);
        db->fts_file_uid = e->uid;
    }
    return db->fts_file;
}

/* The index of the stand-in; NULL if the file has none that is of use. */
static FtsIndex *open_index(Db *db, Arena *a, Table *t, Table *to, CacheSet *cs) {
    const DirEntry *e = store_index(db, t, FTS_FILE_SEQ);
    if (!e || !fts_index_on()) return NULL;
    const FtsFile *f = file_of(db, e);
    if (!f || f->ncols != (uint32_t)t->ncols) return NULL;
    FtsIndex *ix = xcalloc(1, sizeof *ix);
    ix->cset = cs;
    ix->ncols = t->ncols;
    hm_init(&ix->terms, false);
    FtsCold *c = ix->cold = xcalloc(1, sizeof *c);
    c->f = f;
    c->nrow = (int64_t)t->root_rows;
    c->over_t = table_shell(to);
    Fill fill;
    cold_fill_begin(&fill, c->over_t);
    Since s = {ix, &fill, 0, 0};
    bool ok = store_delta_rows(db, t, e->src_gen, store_index_age(t->root_rows), new_row, kept, &s);
    cold_fill_end(&fill);
    if (!ok && store_index_old(db, t, e)) db->index_built = true; /* (it is stored again after the statement) */
    if (ok) bury(&s, f->nrows);
    ix->ntok = (int64_t)f->ntok - s.lost;
    const size_t changed = c->over_t->rows.len;
    if (ok && changed) {
        table_touch(c->over_t);
        c->over = fts_index_get(c->over_t, a);
        ok = c->over != NULL && fts_index_has_tf(c->over);
        if (ok) ix->ntok += fts_index_tokens(c->over);
    }
    if (ok && f->nrows - c->ndead + changed == t->root_rows) {
        ix->serial = fts_new_serial();
        return ix;
    }
    fts_index_free(ix);
    return NULL;
}

static bool any_row(void *ud, int64_t rowid, const uint8_t *data, uint32_t len) {
    (void)ud, (void)rowid, (void)data, (void)len;
    return false;
}

void fts_index_offer(Db *db, Table *t) {
    if (!db->pager || !t->fts || !t->uid || t->origin || t->partial || t->unsorted || t->rows.len < STORED_INDEX_ROWS ||
        !fts_index_on()) {
        return;
    }
    CacheSet *cs = cache_use(t);
    if (!cs) return;
    cache_build_lock(cs);
    const DirEntry *e = cs->fts ? NULL : store_index(db, t, FTS_FILE_SEQ);
    bool ok = e && store_pin_view(db);
    if (ok) { /* nothing changed since it was stored, in the file or after */
        table_tree_lock();
        ok = t->tree && t->tree->flushed >= t->log_all && t->log.len == 0 && t->tree->root == t->root;
        table_tree_unlock();
        ok = ok && store_changed_rows(db, t, e->src_gen, 0, any_row, NULL);
    }
    const FtsFile *f = ok ? file_of(db, e) : NULL;
    if (f) {
        FtsIndex *ix = xcalloc(1, sizeof *ix);
        ix->cset = cs;
        hm_init(&ix->terms, false);
        if (fts_build_from(ix, t, f)) cs->fts = ix;
        else fts_index_free(ix);
    }
    cache_build_unlock(cs);
}

void fts_cold_end(Table *to) {
    CacheSet *cs = to->fts ? cache_peek(to) : NULL;
    if (!cs || !cs->fts || !cs->fts->cold) return;
    if (cs->fts->block) to->rows.len = 0; /* (they are not rows of its own) */
    fts_index_free(cs->fts);
    cs->fts = NULL;
}

/* ---- the rows ---- */

/* The slots of the rows that may match (*exact: they all do), or of those
 * that can be among the first k by `rank` (or NULL); false: not to be found
 * this way. */
static bool find_slots(Scan *sc, const FtsIndex *ix, const Expr *m, const Expr *rank, const uint32_t **slots, size_t *n, bool *exact) {
    EvalCtx *ctx = sc->ctx;
    Value q;
    const double *w = NULL;
    if (rank && !fts_weights(ctx, rank, fts_match_table(m->fts)->fts, &w)) return false;
    FqNode *tree = eval_expr(ctx, m->b, &q) ? fts_match_query(ctx, m->fts, q) : NULL;
    if (!tree) return false;
    if (m->fts->only_col >= 0) tree = fts_query_restrict(ctx->arena, tree, ix->ncols, m->fts->only_col);
    const FtsCand c = fts_index_candidates(ix, tree, ctx->arena);
    if (c.all || ix->cold->failed || ((w || !fts_cands_exact(tree)) && ix->byid.len > WORDS_FOR_PLACES)) return false;
    *slots = c.pos;
    *n = c.n;
    *exact = m->fts->only_col < 0 && fts_cands_exact(tree);
    return !rank || fts_match_topk(ctx, m->fts, q, c.pos, c.n, (size_t)sc->topk_k, false, true, w, slots, n);
}

typedef struct FoundRow {
    int64_t rowid;
    uint32_t slot;
} FoundRow;

static int by_id(const void *a, const void *b) {
    const int64_t x = ((const FoundRow *)a)->rowid, y = ((const FoundRow *)b)->rowid;
    return (x > y) - (x < y);
}

/* Does e read the values of the rows of the source whose columns begin at
 * base? (Not their rowids, nor what MATCH and bm25 say about them.) */
static bool reads_values(const Expr *e, int base, int ncols) {
    if (!e || e->konst) return false;
    if (e->kind == EX_COLUMN) return e->depth == 0 && e->col >= base && e->col < base + ncols;
    if (e->sub || e->win || e->kind == EX_STAR) return true;
    if (e->kind == EX_MATCH) return reads_values(e->b, base, ncols);
    if (e->kind == EX_FTS_AUX && e->fts_fn >= FTS_FN_HIGHLIGHT) return true; /* (snippet too) */
    bool r = reads_values(e->a, base, ncols) || reads_values(e->b, base, ncols) || reads_values(e->c, base, ncols);
    for (int i = e->kind == EX_FTS_AUX; i < e->nargs; i++) r = r || reads_values(e->args[i], base, ncols);
    for (int i = 0; i < e->nagg_order; i++) r = r || reads_values(e->agg_order[i].e, base, ncols);
    return r;
}

/* ORDER BY the name of a result column? (Not bound: what it reads, the result does.) */
static bool result_name(const Select *s, const Expr *e) {
    for (int i = 0; i < s->ncols && e->kind == EX_COLUMN && !e->table; i++) {
        const char *as = s->cols[i].alias;
        if (as && ascii_casecmp_n(as, strlen(as), e->name, strlen(e->name)) == 0) return true;
    }
    return false;
}

/* highlight() or snippet()? (Subqueries know those of their own tables only.) */
static bool shows_text(const Expr *e) {
    if (!e) return false;
    bool r = (e->kind == EX_FTS_AUX && e->fts_fn >= FTS_FN_HIGHLIGHT) || shows_text(e->a) || shows_text(e->b) || shows_text(e->c);
    for (int i = 0; i < e->nargs; i++) r = r || shows_text(e->args[i]);
    for (int i = 0; i < e->nagg_order; i++) r = r || shows_text(e->agg_order[i].e);
    return r;
}

/* … when all of s is bound, with its subqueries. */
static bool bound_reads_values(const Select *s, const Source *src) {
    bool r = shows_text(s->where) || shows_text(s->having);
    for (int c = 0; c < src->t->ncols; c++) r = r || src->used[c];
    for (int i = 0; i < s->ncols; i++) r = r || shows_text(s->cols[i].e);
    for (int i = 0; i < s->norder; i++) r = r || shows_text(s->order[i].e);
    for (int i = 0; i < s->ngroup; i++) r = r || shows_text(s->group[i]);
    for (int i = 0; i < s->nfrom; i++) r = r || shows_text(s->from[i].on);
    return r;
}

static bool select_reads_values(const Select *s, const Source *src) {
    const int base = src->join_base ? src->join_base - 1 : src->base, ncols = src->t->ncols;
    bool r = reads_values(s->where, base, ncols) || reads_values(s->having, base, ncols);
    for (int i = 0; i < s->ncols; i++) r = r || reads_values(s->cols[i].e, base, ncols);
    for (int i = 0; i < s->norder; i++) r = r || (!result_name(s, s->order[i].e) && reads_values(s->order[i].e, base, ncols));
    for (int i = 0; i < s->ngroup; i++) r = r || reads_values(s->group[i], base, ncols);
    for (int i = 0; i < s->nfrom; i++) r = r || s->from[i].nusing || s->from[i].natural || s->from[i].nargs || reads_values(s->from[i].on, base, ncols);
    return r;
}

/* Those of the n rows that are among ids, too (both ascending). */
static size_t in_both(FoundRow *f, size_t n, const Need *of) {
    size_t m = 0;
    for (size_t i = 0, j = 0; i < n && j < (size_t)of->nids; i++) {
        while (j < (size_t)of->nids && of->ids[j] < f[i].rowid) j++;
        if (j < (size_t)of->nids && of->ids[j] == f[i].rowid) f[m++] = f[i];
    }
    return m;
}

/* The rows of the slots (of: only its ids) into the stand-in; values: with
 * their values, else all NULL. */
static bool read_rows(Db *db, FtsIndex *ix, const Table *t, Table *to, const uint32_t *slots, size_t n, const Need *of, bool values, Arena *a) {
    const FtsCold *c = ix->cold;
    const uint32_t base = c->f->nrows;
    FoundRow *f = arena_alloc_raw(a, sizeof *f * (n + 1));
    int64_t *ids = arena_alloc_raw(a, sizeof *ids * (n + 1)), *all = NULL;
    if (n > base / 64) { /* (each one alone costs as much as 100 in passing) */
        all = arena_alloc_raw(a, sizeof *all * ((size_t)base + 1));
        if (!fts_file_rowids(c->f, all)) return false;
    }
    bool sorted = true;
    for (size_t i = 0; i < n; i++) {
        f[i].slot = slots[i];
        if (slots[i] >= base) f[i].rowid = c->over_t->rows.items[slots[i] - base]->rowid;
        else if (all) f[i].rowid = all[slots[i]];
        else if (!fts_file_rowid(c->f, slots[i], &f[i].rowid)) return false;
        sorted = sorted && (i == 0 || f[i - 1].rowid < f[i].rowid);
    }
    if (!sorted) qsort(f, n, sizeof *f, by_id);
    if (of) n = in_both(f, n, of);
    for (size_t i = 0; i < n; i++) ids[i] = f[i].rowid;
    if (values) {
        const Need need = {.n = n, .ids = ids, .nids = (int)n};
        if (!cold_read(db, t, to, &need) || to->rows.len != n) return false;
    } else {
        const size_t each = sizeof(Row) + sizeof(Value) * (size_t)(to->ncols + 1);
        ix->block_len = n * each;
        ix->block = big_alloc(ix->block_len + 1, 1 << 21); /* (zeros, on large pages) */
        ix->block_cols = to->ncols;
        rows_reserve(to, n);
        for (size_t i = 0; i < n; i++) {
            Row *r = to->rows.items[i] = (Row *)(void *)(ix->block + i * each);
            r->rowid = ids[i];
            r->refs = 1;
            r->vals[to->ncols].u.i = f[i].slot;
        }
        to->rows.len = n;
        to->cold_work = 1; /* filled */
        table_touch(to);
        to->last_rowid = t->last_rowid;
        return true;
    }
    fts_map_reserve(ix, n);
    for (size_t i = 0; i < n; i++) fts_map_put(ix, (uintptr_t)to->rows.items[i]->vals, f[i].slot);
    return true;
}

bool fts_cold_find(Scan *sc, Table *t, Table *to, const Expr *where, FtsFound *f) {
    const Expr *m = f->m = fts_match_term(where, to, false);
    CacheSet *cs = m && cold_charge(t, 0) ? cache_use(to) : NULL;
    f->ix = NULL;
    if (!cs) return false;
    fts_cold_end(to);
    f->ix = open_index(sc->ctx->db, sc->ctx->arena, t, to, cs);
    if (!f->ix) return false;
    cs->fts = f->ix;
    /* `WHERE t MATCH q ORDER BY rank LIMIT k` and nothing else */
    const Expr *e = sc->topk_e;
    f->rank = sc->sl->n == 1 && m == where && fts_by_rank(e, m->fts, false) ? e : NULL;
    DbError *saved = sc->ctx->err, scratch = {0};
    sc->ctx->err = &scratch;
    f->n = 0;
    f->there = find_slots(sc, f->ix, m, f->rank, &f->slots, &f->n, &f->exact);
    sc->ctx->err = saved;
    return true;
}

bool fts_cold_rows(Scan *sc, int k, Table *t, Table *to, const FtsFound *f, const Need *of, bool *ok) {
    Db *db = sc->ctx->db;
    FtsIndex *ix = f->ix;
    const Expr *rank = f->rank, *e = sc->topk_e;
    const size_t n = of && (size_t)of->nids < f->n ? (size_t)of->nids : f->n; /* (at the most) */
    bool found = f->there;
    const Source *src = &sc->sl->src[k];
    const Select *s = sc->ctx->sel;
    const bool values = !s || (sc->sl->n > 1 && src->used ? bound_reads_values(s, src) : select_reads_values(s, src));
    uint64_t work = fts_cold_nslots(ix) / 64;
    for (size_t i = 0; i < ix->byid.len; i++) work += ix->byid.items[i]->n / 32;
    work += !values ? n / 4 : cold_ids_cost(db, t, n);
    found = found && cold_charge(t, work < t->root_rows ? work : t->root_rows); /* (reading all takes no less) */
    if (found && !ix->cold->failed) *ok = read_rows(db, ix, t, to, f->slots, f->n, of, values, sc->ctx->arena);
    if (!found || !*ok || ix->cold->failed) {
        fts_cold_end(to);
        return false;
    }
    if (rank) sc->rows_read = n;
    if (rank || of) to->cold_work = COLD_BEST;
    plan_note(db, "SEARCH %s USING FTS5 POSTINGS (MATCH)", sc->sl->src[k].name);
    if (rank) {
        plan_note(db, "TOP %lld BY %s FROM THE POSTINGS", (long long)sc->topk_k, e->fts_fn == FTS_FN_RANK ? "rank" : "bm25()");
    }
    if (db_shares(db)) cache_searched(t);
    return true;
}

bool fts_cold_fill(Scan *sc, Table *t, Table *to, const Expr *where, bool *ok) {
    FtsFound f;
    if (!fts_cold_find(sc, t, to, where, &f) || !fts_cold_rows(sc, 0, t, to, &f, NULL, ok)) return false;
    if (f.m == where && f.exact) sc->exact = true;
    return true;
}
