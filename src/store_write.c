#include "store_write.h"

#include "blob.h"
#include "btree.h"
#include "codec.h"
#include "cacheset.h"
#include "colidx_file.h"
#include "fts_file.h"
#include "fts_index.h"
#include "methods.h"
#include "store.h"
#include "colindex.h"

#include <stdlib.h>
#include <string.h>

/* ---- catalog records and their directories ---- */

uint8_t *store_read_catalog(Pager *p, const PagerView *v, const Branch *b) {
    if (b->cat_len > (uint64_t)v->page_count * PAGE_SIZE) return NULL;
    uint8_t *buf = xmalloc((size_t)b->cat_len + 1);
    if (pager_read_chain(p, b->cat_root, buf, b->cat_len)) return buf;
    free(buf);
    return NULL;
}

/* In the server other sessions may have b (hub_commit.c flush makes good
 * what an object lacks): they look at trees_gen first, and at the list only if
 * that is b's (branch_trees), so nobody has a list that goes here. */
void store_set_trees(Branch *b, const DirEntry *e, size_t n, uint64_t gen) {
    DirEntry *new = xmalloc(sizeof(DirEntry) * (n + 1)), *was = b->trees;
    if (n) memcpy(new, e, sizeof(DirEntry) * n);
    __atomic_store_n(&b->trees, new, __ATOMIC_RELAXED);
    __atomic_store_n(&b->ntrees, n, __ATOMIC_RELAXED);
    __atomic_store_n(&b->trees_gen, gen, __ATOMIC_RELEASE);
    free(was);
}

bool store_branch_trees(Pager *p, const PagerView *v, Branch *b) {
    size_t have;
    if (branch_trees(b, &have)) return true;
    if (!b->cat_root) {
        store_set_trees(b, NULL, 0, b->cat_gen);
        return true;
    }
    uint8_t *buf = store_read_catalog(p, v, b);
    if (!buf) return false;
    Arena a;
    arena_init(&a, 4096);
    Dec d = {buf, buf + b->cat_len, true};
    size_t n, ni;
    DirEntry *e = catrec_dec_dir(&d, &a, &n, &ni);
    if (e) store_set_trees(b, e, n + ni, b->cat_gen);
    arena_free(&a);
    free(buf);
    return e != NULL;
}

/* ---- pages other branches still have ---- */

/* Pages written after a branch's last fork are its own; for older ones
 * the other branches' trees of the same table are looked up. */
typedef struct ShareCtx {
    Pager *p;
    uint64_t fork_gen;
    VEC(PageNo) roots;
} ShareCtx;

static bool page_shared(void *ud, PageNo page, bool chain, int64_t key, uint64_t gen) {
    const ShareCtx *s = ud;
    if (gen > s->fork_gen) return false;
    for (size_t i = 0; i < s->roots.len; i++) {
        if (bt_holds(s->p, s->roots.items[i], page, chain, key, true)) return true;
    }
    return false;
}

/* The trees of table uid in every branch but b; false if one is damaged. */
static bool other_trees(StoreCommit *c, const Branch *b, uint64_t uid, ShareCtx *s) {
    s->p = c->pager;
    s->fork_gen = b->fork_gen;
    s->roots.len = 0;
    for (size_t i = 0; i < c->n; i++) {
        Branch *o = c->branches[i];
        if (o == b) continue;
        if (!store_branch_trees(c->pager, c->view, o)) return false;
        for (size_t k = 0; k < o->ntrees; k++) {
            const DirEntry *e = &o->trees[k];
            if (e->uid != uid || !e->root) continue;
            bool have = false;
            for (size_t j = 0; j < s->roots.len && !have; j++) have = s->roots.items[j] == e->root;
            if (!have) vec_push(&s->roots, e->root);
        }
    }
    return true;
}

static bool free_tree(StoreCommit *c, const Branch *b, uint64_t uid, PageNo root) {
    ShareCtx s = {0};
    BtShare sh = {page_shared, &s};
    bool ok = other_trees(c, b, uid, &s) && bt_free(c->pager, root, s.roots.len ? &sh : NULL);
    vec_free(&s.roots);
    return ok;
}

static bool free_catalog(StoreCommit *c, const Branch *b) {
    for (size_t i = 0; i < c->n; i++) {
        const Branch *o = c->branches[i];
        if (o != b && o->cat_root == b->cat_root) return true;
    }
    return !b->cat_root || pager_free_chain(c->pager, b->cat_root);
}

/* ---- rows ---- */

static int by_int64(const void *a, const void *b) {
    int64_t x = *(const int64_t *)a, y = *(const int64_t *)b;
    return (x > y) - (x < y);
}

/* First position ≥ from whose rowid is ≥ rowid (steps doubling from from:
 * the changed rowids are looked up in ascending order). */
static size_t find_rowid(const Table *t, size_t from, int64_t rowid) {
    size_t n = t->rows.len, step = 1, lo = from, hi = from;
    while (hi < n && t->rows.items[hi]->rowid < rowid) {
        lo = hi + 1;
        hi += step;
        step *= 2;
    }
    if (hi > n) hi = n;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (t->rows.items[mid]->rowid < rowid) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

/* Encoded changes on their way into a tree, applied in batches of ~32 MB
 * (a whole table encoded at once took as much memory again as its rows).
 *
 * Area row_write. Method values: a row's values are encoded into the
 * batch, and bt_apply makes a cell of them (an allocation and a copy a
 * row). Method cells: a row that fits a leaf is encoded as the finished
 * cell at once, which bt_apply takes as it is. The batches end at the
 * same rows and the changes come in the same order either way, so the
 * file is the same byte for byte (tools/row_write_same.py). */
typedef struct Writer {
    Pager *p;
    const BtShare *sh;
    BtTree tree;
    VEC(BtChange) ch;
    VEC(size_t) off;
    StrBuf sb;
    bool cells;   /* method cells */
    size_t bytes; /* the values' bytes in the batch (cell headers not counted): where it ends */
} Writer;

static bool row_write_cells(void) { return strcmp(default_method("row_write"), "cells") == 0; }

static bool writer_flush(Writer *w) {
    for (size_t i = 0; i < w->ch.len; i++) {
        if (!w->ch.items[i].del) w->ch.items[i].data = (const uint8_t *)w->sb.buf + w->off.items[i];
    }
    bool ok = bt_apply(w->p, &w->tree, w->ch.items, w->ch.len, w->sh, &w->tree);
    w->ch.len = w->off.len = 0;
    w->bytes = 0;
    sb_clear(&w->sb);
    return ok;
}

static bool writer_put(Writer *w, const Table *t, const Row *r) {
    enum { BATCH_BYTES = 32 << 20 };
    size_t at = w->sb.len, n = 0;
    vec_push(&w->off, at);
    if (w->cells) {
        for (int c = 0; c < t->ncols; c++) n += enc_value_size(r->vals[c]);
    }
    if (w->cells && n <= BT_LOCAL_MAX) {
        sb_reserve(&w->sb, BT_CELL_HDR + n);
        uint8_t *p = (uint8_t *)w->sb.buf + at;
        bt_cell_header(p, r->rowid, (uint32_t)n);
        p += BT_CELL_HDR;
        for (int c = 0; c < t->ncols; c++) p = enc_value_at(p, r->vals[c]);
        w->sb.len = at + BT_CELL_HDR + n;
        vec_push(&w->ch, ((BtChange){r->rowid, false, NULL, (uint32_t)(BT_CELL_HDR + n), true}));
    } else { /* (also a value for a chain: bt_apply writes it) */
        for (int c = 0; c < t->ncols; c++) enc_value(&w->sb, r->vals[c]);
        n = w->sb.len - at;
        vec_push(&w->ch, ((BtChange){r->rowid, false, NULL, (uint32_t)n, false}));
    }
    w->bytes += n;
    return w->bytes < BATCH_BYTES || writer_flush(w);
}

/* The rows whose rowids are in log[0 .. n), as they are in t now. */
static bool put_changes(Writer *w, const Table *t, int64_t *log, size_t n) {
    size_t pos = 0;
    bool sorted = true, ok = true;
    for (size_t i = 1; i < n && sorted; i++) sorted = log[i - 1] < log[i];
    if (!sorted) qsort(log, n, sizeof *log, by_int64);
    /* (rows added at the end: found without a search) */
    if (t->rows.len > n && t->rows.items[t->rows.len - n]->rowid == log[0]) pos = t->rows.len - n;
    for (size_t i = 0; i < n && ok; i++) {
        if (i && log[i] == log[i - 1]) continue;
        pos = find_rowid(t, pos, log[i]);
        if (pos < t->rows.len && t->rows.items[pos]->rowid == log[i]) {
            ok = writer_put(w, t, t->rows.items[pos]);
        } else {
            vec_push(&w->off, w->sb.len);
            vec_push(&w->ch, ((BtChange){log[i], true, NULL, 0, false}));
        }
    }
    return ok;
}

/* The tree of t after its changes: the rows its log names applied to the
 * file's tree, or a new tree from all rows when most changed. */
static bool write_table(StoreCommit *c, const Branch *b, const Table *t, BtTree *out) {
    const TableTree *file = t->tree; /* (only commits change it: one at a time) */
    *out = (BtTree){file->root, file->gen, file->rows};
    uint64_t end = t->log_from + t->log.len;
    if (file->flushed >= end) return true;
    bool whole = file->flushed < t->log_all;
    if (whole && t->partial) return false; /* (its rows are not all here) */
    ShareCtx s = {0};
    BtShare sh = {page_shared, &s};
    if (file->root && c->n > 1 && !other_trees(c, b, t->uid, &s)) return false;
    Writer w = {.p = c->pager, .sh = s.roots.len ? &sh : NULL, .tree = *out, .cells = row_write_cells()};
    sb_init(&w.sb);
    bool ok = true;
    if (whole) {
        if (file->root) ok = bt_free(c->pager, file->root, w.sh);
        w.tree = (BtTree){0, pager_next_gen(c->pager), 0};
        for (size_t i = 0; i < t->rows.len && ok; i++) ok = writer_put(&w, t, t->rows.items[i]);
    } else {
        size_t from = file->flushed > t->log_from ? (size_t)(file->flushed - t->log_from) : 0, n = t->log.len - from;
        int64_t *log = xmalloc(sizeof(int64_t) * n); /* (t may be read by others: sorted aside) */
        memcpy(log, t->log.items + from, sizeof(int64_t) * n);
        ok = put_changes(&w, t, log, n);
        free(log);
    }
    ok = ok && writer_flush(&w);
    *out = w.tree;
    vec_free(&w.ch);
    vec_free(&w.off);
    sb_free(&w.sb);
    vec_free(&s.roots);
    return ok;
}

/* ---- branches ---- */

/* What a changed branch's catalog becomes. */
typedef struct NewCatalog {
    Branch *b;
    Table **t;       /* in creation order */
    DirEntry *e;     /* the tables' trees, then those of ni indexes */
    uint64_t *hash;
    size_t n, ni;
    /* its record before (put back on failure) */
    uint32_t old_root, old_len;
    uint64_t old_gen;
    bool written;    /* a new record was written */
} NewCatalog;

static int by_table_seq(const void *a, const void *b) {
    const Table *x = *(Table *const *)a, *y = *(Table *const *)b;
    return (x->seq > y->seq) - (x->seq < y->seq);
}

static void new_catalog(NewCatalog *nc, Branch *b) {
    size_t it = 0;
    const HmEntry *he;
    *nc = (NewCatalog){.b = b, .old_root = b->cat_root, .old_len = b->cat_len, .old_gen = b->cat_gen};
    nc->t = xmalloc(sizeof(Table *) * (b->cat.tables.len + 1));
    while (hm_next(&b->cat.tables, &it, &he)) {
        if (!((const Table *)he->value)->temp) nc->t[nc->n++] = he->value; /* (TEMP tables stay out) */
    }
    if (nc->n > 1) qsort(nc->t, nc->n, sizeof *nc->t, by_table_seq);
    size_t most = 2 * nc->n + b->vindexes.len; /* (one keyword index per table) */
    for (size_t i = 0; i < nc->n; i++) { /* (those with a collation twice: write_column_indexes) */
        most += 2 * (nc->t[i]->keys.len + nc->t[i]->indexes.len) + nc->t[i]->xindexes.len;
    }
    nc->e = xcalloc(most + 1, sizeof *nc->e);
    nc->hash = xcalloc(nc->n + 1, sizeof *nc->hash);
}

static void free_new_catalog(NewCatalog *nc) {
    free(nc->t);
    free(nc->e);
    free(nc->hash);
}

/* ---- stored indexes ---- */

/* Rows of t that this commit changes (all of them when it is written
 * anew). */
static uint64_t rows_changed(const Table *t) {
    uint64_t end = t->log_from + t->log.len;
    if (t->tree->flushed >= end) return 0;
    return t->tree->flushed < t->log_all ? UINT64_MAX / 4 : end - t->tree->flushed;
}

typedef struct IndexJob {
    StoreCommit *c;
    NewCatalog *nc;
    const uint64_t *rows_new; /* per table: rows_changed */
    bool changed, ok;
} IndexJob;

static bool one_more(void *ud, int64_t rowid, const uint8_t *data, uint32_t len) {
    (void)rowid, (void)data, (void)len;
    size_t *left = ud;
    return *left && --*left;
}

static bool as_it_was(void *ud, uint64_t rows, int64_t max) {
    (void)ud, (void)rows, (void)max;
    return true;
}

/* Must a lookup by e's data look at many rows besides it? (All rows of a
 * page count that changed: changes all over the table age an index long
 * before its eighth has changed.) */
static bool old_data(const IndexJob *j, size_t i, const DirEntry *e) {
    const DirEntry *t = &j->nc->e[i];
    const BtTree tree = {t->root, t->root_gen, t->rows};
    const uint64_t worth = bt_worth(bt_descent(j->c->pager, t->root), t->rows);
    size_t left = (worth < store_index_age(t->rows) ? (size_t)worth : store_index_age(t->rows)) / 2;
    const BtDelta cb = {.row = one_more, .keep = as_it_was, .ud = &left};
    return !bt_delta(j->c->pager, &tree, e->src_gen, &cb) && !left;
}

/* An index of table i keeps its data in the file while not too many rows
 * changed since; then its data in memory, if it is there and up to date
 * (encode), is written in place of it. (What is left out of the directory
 * is freed.) */
static void write_index(IndexJob *j, size_t i, uint64_t seq, bool (*encode)(const Table *t, uint64_t seq, BlobOut *o)) {
    NewCatalog *nc = j->nc;
    if (!j->ok) return;
    const Table *t = nc->t[i];
    DirEntry e = {0};
    for (size_t k = 0; k < nc->b->ntrees; k++) {
        const DirEntry *x = &nc->b->trees[k];
        if (x->owner == t->uid && x->seq == seq) e = *x;
    }
    uint64_t rows = nc->e[i].rows, most = rows / 8 + 1000;
    if (e.uid) e.changed += j->rows_new[i];
    const bool wanted = !e.uid || e.changed > most || (j->c->indexes && rows >= STORED_INDEX_ROWS && old_data(j, i, &e)), of_use = e.uid && e.changed <= rows / 2 + most;
    if (wanted && rows >= STORED_INDEX_ROWS && j->c->index_later) {
        *j->c->index_later = true;
        if (e.uid && !of_use) e.uid = 0, j->changed = true;
    } else if (wanted) {
        BlobOut *o = blob_begin(j->c->pager);
        blob_ask(o, j->c->stop, j->c->stop_ud);
        BtTree tree;
        uint64_t len;
        const bool there = rows >= STORED_INDEX_ROWS && encode(t, seq, o);
        j->ok = blob_end(o, &tree, &len);
        if (there) {
            uint64_t gen = pager_next_gen(j->c->pager);
            uint64_t uid = (uint64_t)1 << 63 | gen << 16 | j->c->nblobs++; /* (a generation is committed once) */
            e = (DirEntry){uid, tree.root, tree.gen, tree.rows, (int64_t)len, 0, t->uid, seq, gen, 0};
            j->changed = true;
        } else if (e.uid && !of_use) {
            e.uid = 0;
            j->changed = true;
        }
    }
    if (e.uid) nc->e[nc->n + nc->ni++] = e;
}

static void write_vector_index(void *ud, const char *table, uint64_t seq) {
    IndexJob *j = ud;
    const NewCatalog *nc = j->nc;
    size_t i = 0;
    while (i < nc->n && ascii_casecmp_n(nc->t[i]->name, strlen(nc->t[i]->name), table, strlen(table)) != 0) i++;
    if (i < nc->n) write_index(j, i, seq, vindex_encode_data);
}

static bool encode_column_index(const Table *t, uint64_t seq, BlobOut *o) {
    for (int plain = 0; plain < 2; plain++) {
        size_t n = plain ? t->indexes.len : t->keys.len;
        const TableKey *k = plain ? t->indexes.items : t->keys.items;
        for (size_t i = 0; i < n; i++) {
            if (k[i].seq != seq) continue;
            StrBuf sb;
            sb_init(&sb);
            bool ok = colidx_encode(t, &k[i], &sb);
            if (ok) blob_put(o, sb.buf, sb.len);
            sb_free(&sb);
            return ok;
        }
    }
    return false;
}

static bool encode_values(const Table *t, uint64_t seq, BlobOut *o) {
    StrBuf sb;
    sb_init(&sb);
    const bool ok = colidx_encode_values(t, seq & ~VALUES_SEQ, &sb);
    if (ok) blob_put(o, sb.buf, sb.len);
    sb_free(&sb);
    return ok;
}

static void write_column_indexes(IndexJob *j, size_t i) {
    const Table *t = j->nc->t[i];
    for (size_t x = 0; x < t->xindexes.len; x++) write_index(j, i, VALUES_SEQ | t->xindexes.items[x].seq, encode_values);
    for (int plain = 0; plain < 2; plain++) {
        size_t n = plain ? t->indexes.len : t->keys.len;
        const TableKey *k = plain ? t->indexes.items : t->keys.items;
        for (size_t x = 0; x < n; x++) {
            write_index(j, i, k[x].seq, encode_column_index);
            bool collated = false;
            for (int c = 0; c < k[x].n && !collated; c++) collated = key_coll(t, &k[x], c);
            if (collated) write_index(j, i, VALUES_SEQ | k[x].seq, encode_values);
        }
    }
}

static bool encode_words(const Table *t, uint64_t seq, BlobOut *o) {
    (void)seq;
    CacheSet *cs = cacheset_share((Table *)t); /* (without waiting for who uses it: they may wait for this commit) */
    bool ok = false;
    if (cs && cache_build_trylock(cs)) {
        ok = cs->fts && fts_index_is(cs->fts, t) && fts_encode(cs->fts, o);
        cache_build_unlock(cs);
    }
    if (cs) cacheset_release(cs);
    return ok;
}

/* The changed tables' trees, and the trees of dropped tables freed. */
static bool write_trees(StoreCommit *c, NewCatalog *nc, bool *changed) {
    Branch *b = nc->b;
    if (!store_branch_trees(c->pager, c->view, b)) return false;
    uint64_t *rows_new = xmalloc(sizeof *rows_new * (nc->n + 1));
    bool ok = true;
    for (size_t i = 0; i < nc->n && ok; i++) {
        const Table *t = nc->t[i];
        BtTree tree;
        rows_new[i] = rows_changed(t);
        ok = write_table(c, b, t, &tree);
        if (!ok) break;
        *changed |= tree.root != t->tree->root || tree.gen != t->tree->gen;
        nc->e[i] = (DirEntry){.uid = t->uid, .root = tree.root, .root_gen = tree.gen, .rows = tree.rows, .last_rowid = t->last_rowid};
    }
    if (ok) {
        IndexJob j = {c, nc, rows_new, false, true};
        for (size_t i = 0; i < nc->n; i++) {
            write_column_indexes(&j, i);
            if (nc->t[i]->fts) write_index(&j, i, FTS_FILE_SEQ, encode_words);
        }
        vindex_each(&b->vindexes, write_vector_index, &j);
        ok = j.ok;
        *changed |= j.changed;
    }
    free(rows_new);
    if (!ok) return false;
    for (size_t k = 0; k < b->ntrees; k++) {
        bool there = false;
        for (size_t i = 0; i < nc->n + nc->ni && !there; i++) there = nc->e[i].uid == b->trees[k].uid;
        if (there) continue;
        *changed = true;
        if (!free_tree(c, b, b->trees[k].uid, b->trees[k].root)) return false;
    }
    return true;
}

/* The catalog record: the directory, the definitions, the vector indexes. */
static void enc_catalog(NewCatalog *nc, StrBuf *sb) {
    StrBuf defs;
    sb_init(&defs);
    for (size_t i = 0; i < nc->n; i++) {
        size_t at = defs.len;
        catrec_enc_def(&defs, nc->t[i]);
        nc->e[i].def_len = (uint32_t)(defs.len - at);
        nc->hash[i] = catrec_hash(defs.buf + at, defs.len - at);
    }
    catrec_enc_dir(sb, nc->e, nc->n, nc->ni);
    if (defs.len) sb_append(sb, defs.buf, defs.len);
    vindex_encode(&nc->b->vindexes, sb);
    sb_free(&defs);
}

static bool same_catalog(StoreCommit *c, const Branch *b, const StrBuf *sb) {
    if (!b->cat_root || b->cat_len != sb->len) return false;
    uint8_t *buf = store_read_catalog(c->pager, c->view, b);
    bool same = buf && memcmp(buf, sb->buf, sb->len) == 0;
    free(buf);
    return same;
}

static bool write_branch(StoreCommit *c, NewCatalog *nc) {
    Branch *b = nc->b;
    bool changed = false;
    if (!write_trees(c, nc, &changed)) return false;
    StrBuf sb;
    sb_init(&sb);
    enc_catalog(nc, &sb);
    bool ok = true;
    if (changed || !same_catalog(c, b, &sb)) { /* (else: an UPDATE of no row, IF NOT EXISTS, …) */
        ok = free_catalog(c, b);
        PageNo first = ok ? pager_write_chain(c->pager, (const uint8_t *)sb.buf, sb.len) : 0;
        ok = first != 0;
        b->cat_root = first;
        b->cat_len = (uint32_t)sb.len;
        b->cat_gen = pager_next_gen(c->pager);
        store_set_trees(b, nc->e, nc->n + nc->ni, b->cat_gen); /* (for the branches after it) */
        nc->written = true;
    }
    sb_free(&sb);
    return ok;
}

/* After the commit: the tables' trees are the new ones, up to the changes
 * each table had. */
static void branch_written(NewCatalog *nc, uint64_t gen) {
    Branch *b = nc->b;
    table_tree_lock();
    for (size_t i = 0; i < nc->n; i++) {
        Table *t = nc->t[i];
        const DirEntry *e = &nc->e[i];
        uint64_t end = t->log_from + t->log.len;
        if (t->tree->flushed < end) {
            *t->tree = (TableTree){t->tree->refs, e->root, e->root_gen, e->rows, end};
            __atomic_store_n(&t->mem_gen, gen, __ATOMIC_RELEASE);
        }
        /* (a table that did not change may be in use by readers: nothing
         * is stored in it, not even the same values) */
        if (t->root_gen == e->root_gen && t->def_hash == nc->hash[i] && !t->log.len) continue;
        t->root = e->root;
        __atomic_store_n(&t->root_gen, e->root_gen, __ATOMIC_RELEASE);
        t->root_rows = e->rows;
        t->def_hash = nc->hash[i];
        t->log_from = end;
        t->log.len = 0;
    }
    table_tree_unlock();
    b->mem_gen = b->cat_gen;
}

/* The root record: the branch list. u32 STORE_ROOT_FORMAT, i64 next
 * identity, u32 count, then per branch (main first) name, parent (NULL
 * for main), i64 identity, i64 fork generation, u32 first page, i64
 * generation and u32 length of its catalog record. */
static void enc_root(const StoreCommit *c, StrBuf *sb) {
    enc_u32(sb, STORE_ROOT_FORMAT);
    enc_i64(sb, (int64_t)c->next_uid);
    enc_u32(sb, (uint32_t)c->n);
    for (size_t i = 0; i < c->n; i++) {
        const Branch *b = c->branches[i];
        enc_str(sb, b->name);
        enc_str(sb, b->parent);
        enc_i64(sb, (int64_t)b->uid);
        enc_i64(sb, (int64_t)b->fork_gen);
        enc_u32(sb, b->cat_root);
        enc_i64(sb, (int64_t)b->cat_gen);
        enc_u32(sb, b->cat_len);
    }
}

static bool drop_pages(StoreCommit *c, Branch *b) {
    if (!store_branch_trees(c->pager, c->view, b)) return false;
    for (size_t i = 0; i < b->ntrees; i++) {
        if (!free_tree(c, b, b->trees[i].uid, b->trees[i].root)) return false;
    }
    return free_catalog(c, b);
}

bool store_write(StoreCommit *c) {
    NewCatalog *nc = xcalloc(c->n + 1, sizeof *nc);
    size_t k = 0;
    bool ok = pager_begin(c->pager, c->view), some = !c->changed;
    for (size_t i = 0; i < c->n && ok && c->changed; i++) {
        if (!c->changed[i]) continue;
        new_catalog(&nc[k], c->branches[i]);
        ok = write_branch(c, &nc[k]);
        some = some || nc[k].written;
        k++;
    }
    if (ok && c->dropped) ok = drop_pages(c, c->dropped);
    if (ok && some) {
        StrBuf sb;
        sb_init(&sb);
        enc_root(c, &sb);
        ok = pager_commit(c->pager, c->view, sb.buf, (uint32_t)sb.len);
        sb_free(&sb);
    }
    if (!ok || !some) pager_rollback(c->pager);
    for (size_t i = 0; i < k; i++) {
        if (ok) {
            branch_written(&nc[i], c->view->gen);
        } else {
            Branch *b = nc[i].b;
            b->cat_root = nc[i].old_root;
            b->cat_len = nc[i].old_len;
            b->cat_gen = nc[i].old_gen;
            if (nc[i].written) { /* (read again when needed) */
                free(b->trees);
                b->trees = NULL;
            }
        }
        free_new_catalog(&nc[i]);
    }
    free(nc);
    return ok;
}
