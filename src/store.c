/* Store: see store.h and docs/STORAGE.md. */
#include "store.h"
#include "fts.h"
#include "parser.h"

#include "btree.h"
#include "codec.h"
#include "exec_int.h"
#include "pager.h"

#include <stdio.h>
#include <string.h>

#define CATALOG_FORMAT 1
#define CATALOG_ROWID 1
#define ROOT_FORMAT 2 /* first u32 of the branch list record */

/* ---- catalog record ---- */

static void enc_keys(StrBuf *sb, const TableKey *k, size_t n) {
    enc_u32(sb, (uint32_t)n);
    for (size_t i = 0; i < n; i++) {
        enc_u32(sb, (uint32_t)k[i].n);
        for (int j = 0; j < k[i].n; j++) enc_u32(sb, (uint32_t)k[i].cols[j]);
        enc_u8(sb, k[i].primary);
        enc_str(sb, k[i].name);
    }
}

/* root: the table's row tree in the image being written. */
static void enc_table(StrBuf *sb, const Table *t, PageNo root) {
    enc_str(sb, t->name);
    enc_u32(sb, (uint32_t)t->ncols);
    for (int i = 0; i < t->ncols; i++) {
        const Column *c = &t->cols[i];
        enc_str(sb, c->name);
        enc_str(sb, c->decl_type);
        enc_u8(sb, c->not_null);
        enc_str(sb, c->default_sql);
        enc_str(sb, c->gen_sql);
        enc_str(sb, c->gen_model);
        enc_str(sb, c->gen_fp);
    }
    enc_i64(sb, t->last_rowid);
    enc_i64(sb, t->ipk);
    enc_u32(sb, root);
    enc_keys(sb, t->keys.items, t->keys.len);
    enc_keys(sb, t->indexes.items, t->indexes.len);
    enc_u32(sb, (uint32_t)t->nchecks);
    for (int i = 0; i < t->nchecks; i++) enc_str(sb, t->checks[i]);
}

static char *dup_opt(const char *s) { return s ? xstrndup(s, strlen(s)) : NULL; }

static bool dec_keys(Dec *d, Arena *a, Table *t, bool plain) {
    uint32_t n = dec_u32(d);
    for (uint32_t i = 0; i < n && d->ok; i++) {
        uint32_t nc = dec_u32(d);
        if (!d->ok || nc == 0 || nc > (uint32_t)t->ncols) return false;
        TableKey k = {.seq = catalog_next_seq()}; /* load order; dec_order may renumber */
        k.cols = xmalloc(sizeof(int) * nc);
        k.n = (int)nc;
        for (uint32_t j = 0; j < nc; j++) {
            uint32_t c = dec_u32(d);
            k.cols[j] = c < (uint32_t)t->ncols ? (int)c : 0;
            if (c >= (uint32_t)t->ncols) d->ok = false;
        }
        k.primary = dec_u8(d) != 0;
        k.name = dup_opt(dec_str(d, a));
        if (plain) vec_push(&t->indexes, k);
        else vec_push(&t->keys, k);
    }
    return d->ok;
}

static Table *dec_table(Dec *d, Arena *a) {
    char *name = dec_str(d, a);
    if (!name) return NULL;
    Table *t = table_new(name);
    uint32_t ncols = dec_u32(d);
    for (uint32_t i = 0; i < ncols && d->ok; i++) {
        char *cname = dec_str(d, a), *type = dec_str(d, a);
        bool nn = dec_u8(d) != 0;
        char *dflt = dec_str(d, a);
        char *gen = dec_str(d, a), *gen_model = dec_str(d, a), *gen_fp = dec_str(d, a);
        if (!d->ok || !cname) {
            d->ok = false;
            break;
        }
        table_add_column(t, cname, type ? type : "");
        t->cols[t->ncols - 1].not_null = nn;
        t->cols[t->ncols - 1].default_sql = dup_opt(dflt);
        t->cols[t->ncols - 1].gen_sql = dup_opt(gen);
        t->cols[t->ncols - 1].gen_model = dup_opt(gen_model);
        t->cols[t->ncols - 1].gen_fp = dup_opt(gen_fp);
    }
    t->last_rowid = dec_i64(d);
    int64_t ipk = dec_i64(d);
    t->ipk = ipk >= 0 && ipk < t->ncols ? (int)ipk : -1;
    t->root = dec_u32(d);
    if (d->ok) dec_keys(d, a, t, false);
    if (d->ok) dec_keys(d, a, t, true);
    uint32_t nch = dec_u32(d);
    if (d->ok && nch > 0 && nch <= (uint32_t)(d->end - d->p)) {
        t->checks = xmalloc(sizeof(char *) * nch);
        for (uint32_t i = 0; i < nch; i++) {
            char *s = dec_str(d, a);
            t->checks[t->nchecks++] = s ? dup_opt(s) : xstrndup("", 0);
        }
    } else if (nch > 0) {
        d->ok = false;
    }
    if (!d->ok) {
        table_free(t);
        return NULL;
    }
    return t;
}

/* ---- snapshots ----
 * Per committed row tree, its rows sorted by rowid, each holding a
 * reference (so a pointer seen again is the same, unchanged row). A commit
 * diffs a dirty table against the snapshot of its root: rows that are not
 * the same pointer are the changes. */
struct Snap {
    PageNo root;
    int ncols;   /* row width (rows are shared only with tables this wide) */
    Row **rows;
    size_t n;
    bool used;   /* during commit: a current table still refers to it */
    bool handed; /* during commit: its refs moved to the table's new snapshot */
};

static void snap_add(Db *db, PageNo root, int ncols, Row **rows, size_t n) {
    struct Snap *s = xcalloc(1, sizeof *s);
    s->root = root;
    s->ncols = ncols;
    s->rows = xmalloc(sizeof(Row *) * (n + 1));
    for (size_t i = 0; i < n; i++) {
        s->rows[i] = rows[i];
        rows[i]->refs++;
    }
    s->n = n;
    vec_push(&db->snaps, s);
}

static void snap_free(struct Snap *s, bool unref) {
    if (unref)
        for (size_t i = 0; i < s->n; i++) row_unref(s->rows[i]);
    free(s->rows);
    free(s);
}

static struct Snap *snap_find(Db *db, PageNo root) {
    for (size_t i = 0; i < db->snaps.len; i++)
        if (db->snaps.items[i]->root == root) return db->snaps.items[i];
    return NULL;
}

/* ---- loading ---- */

typedef struct LoadCtx {
    Table *t;
    Arena *a;
    Value *vals;
} LoadCtx;

static bool load_row(void *ud, int64_t rowid, const uint8_t *data, uint32_t len) {
    LoadCtx *lc = ud;
    Dec d = {data, data + len, true};
    for (int i = 0; i < lc->t->ncols; i++) {
        if (d.p < d.end) lc->vals[i] = dec_value(&d, lc->a);
        else memset(&lc->vals[i], 0, sizeof(Value)); /* NULL */
    }
    if (!d.ok) return false;
    vec_push(&lc->t->rows, row_new(lc->t, lc->vals, rowid));
    table_touch(lc->t);
    arena_reset(lc->a);
    return true;
}

static bool grab_record(void *ud, int64_t rowid, const uint8_t *data, uint32_t len) {
    if (rowid == CATALOG_ROWID) sb_append(ud, (const char *)data, len);
    return true;
}

/* fts5 tables: (name, CREATE VIRTUAL TABLE text) pairs after the vector
 * indexes (enc_fts); files written before fts5 end before them. */
static bool dec_fts(Db *db, Dec *d, Arena *a) {
    if (d->p >= d->end) return true;
    uint32_t n = dec_u32(d);
    for (uint32_t i = 0; i < n && d->ok; i++) {
        char *name = dec_str(d, a), *sql = dec_str(d, a);
        Table *t = name ? catalog_find(&db->catalog, name) : NULL;
        if (!d->ok || !t || !sql) return false;
        DbError err = {0};
        Stmt *st = parse_statement(a, sql, strlen(sql), &err);
        bool ok = st && st->kind == ST_CREATE_TABLE && st->create->module &&
                  fts_table_create(t, st->create, true, &err);
        if (!ok) return false;
    }
    return d->ok;
}

/* After the views: column collations (enc_colls). */
static bool dec_colls(Db *db, Dec *d, Arena *a) {
    if (d->p >= d->end) return true;
    uint32_t n = dec_u32(d);
    for (uint32_t i = 0; i < n && d->ok; i++) {
        char *name = dec_str(d, a);
        uint32_t nc = dec_u32(d);
        Table *t = name ? catalog_find(&db->catalog, name) : NULL;
        if (!d->ok || !t || nc != (uint32_t)t->ncols) return false;
        for (uint32_t c = 0; c < nc; c++) {
            uint8_t x = dec_u8(d);
            t->cols[c].coll = x <= COLL_RTRIM ? x : COLL_BINARY;
        }
    }
    return d->ok;
}

/* After the column collations: the keys' own (enc_keycolls). */
static bool dec_keycolls(Db *db, Dec *d, Arena *a) {
    if (d->p >= d->end) return true;
    uint32_t n = dec_u32(d);
    for (uint32_t i = 0; i < n && d->ok; i++) {
        char *name = dec_str(d, a);
        uint8_t which = dec_u8(d);
        uint32_t x = dec_u32(d), nk = dec_u32(d);
        Table *t = name ? catalog_find(&db->catalog, name) : NULL;
        if (!d->ok || !t) return false;
        TableKey *keys = which ? t->indexes.items : t->keys.items;
        size_t len = which ? t->indexes.len : t->keys.len;
        if (x >= len || nk != (uint32_t)keys[x].n || nk == 0) return false;
        int *c = xmalloc(sizeof(int) * (nk + 1));
        for (uint32_t j = 0; j < nk; j++) {
            int v = (int)dec_u8(d) - 1;
            c[j] = v <= COLL_RTRIM ? v : -1;
        }
        free(keys[x].colls);
        keys[x].colls = c;
    }
    return d->ok;
}

/* After the creation order: the views' CREATE VIEW texts (enc_views). */
static bool dec_views(Db *db, Dec *d, Arena *a) {
    if (d->p >= d->end) return true;
    uint32_t n = dec_u32(d);
    for (uint32_t i = 0; i < n && d->ok; i++) {
        char *name = dec_str(d, a), *sql = dec_str(d, a);
        Table *t = name ? catalog_find(&db->catalog, name) : NULL;
        if (!d->ok || !t || !sql) return false;
        free(t->view_sql);
        t->view_sql = xstrndup(sql, strlen(sql));
    }
    return d->ok;
}

/* After the fts5 part: the creation order of the tables and indexes
 * (their seq numbers, enc_order), so minidb_schema and --describe list
 * them as created after a reopen too. Files without it keep the load
 * order. The numbers are renumbered in their order from the counter. */
typedef struct SeqSlot {
    int64_t file;
    uint64_t *slot;
} SeqSlot;

typedef VEC(SeqSlot) SeqSlots;

static int by_file_seq(const void *a, const void *b) {
    const SeqSlot *x = a, *y = b;
    return (x->file > y->file) - (x->file < y->file);
}

static bool dec_seqs(Dec *d, TableKey *keys, size_t n, SeqSlots *v) {
    if (dec_u32(d) != n || !d->ok) return false;
    for (size_t j = 0; j < n; j++) {
        SeqSlot s = {dec_i64(d), &keys[j].seq};
        vec_push(v, s);
    }
    return d->ok;
}

static bool dec_order(Db *db, Dec *d, Table **ts, size_t nt, Arena *a) {
    if (d->p >= d->end) return true;
    SeqSlots v = {0};
    bool ok = dec_u32(d) == nt && d->ok;
    for (size_t i = 0; i < nt && ok; i++) {
        SeqSlot s = {dec_i64(d), &ts[i]->seq};
        vec_push(&v, s);
        ok = dec_seqs(d, ts[i]->keys.items, ts[i]->keys.len, &v) &&
             dec_seqs(d, ts[i]->indexes.items, ts[i]->indexes.len, &v);
    }
    uint32_t nv = ok ? dec_u32(d) : 0;
    for (uint32_t i = 0; i < nv && ok && d->ok; i++) {
        char *name = dec_str(d, a);
        SeqSlot s = {dec_i64(d), name ? vindex_seq_slot(db, name) : NULL};
        if (s.slot) vec_push(&v, s);
    }
    ok = ok && d->ok;
    if (ok && v.len) { /* (an empty catalog: v.items is NULL) */
        qsort(v.items, v.len, sizeof *v.items, by_file_seq);
        for (size_t i = 0; i < v.len; i++) *v.items[i].slot = catalog_next_seq();
    }
    vec_free(&v);
    return ok;
}

static bool load_all(Db *db, const StrBuf *blob, Arena *a) {
    Dec d = {(const uint8_t *)blob->buf, (const uint8_t *)blob->buf + blob->len, true};
    if (dec_u32(&d) != CATALOG_FORMAT || !d.ok) return false;
    uint32_t n = dec_u32(&d);
    VEC(Table *) loaded = {0};
    bool all = true;
    for (uint32_t i = 0; i < n && d.ok && all; i++) {
        Table *t = dec_table(&d, a);
        if (!t) {
            all = false;
            break;
        }
        catalog_put(&db->catalog, t);
        vec_push(&loaded, t);
        if (!t->root) continue;
        /* a tree another branch already loaded: share its rows */
        struct Snap *s = snap_find(db, t->root);
        if (s && s->ncols == t->ncols) {
            for (size_t r = 0; r < s->n; r++) {
                s->rows[r]->refs++;
                vec_push(&t->rows, s->rows[r]);
            }
            table_touch(t);
            continue;
        }
        Arena rowa;
        arena_init(&rowa, 16 * 1024);
        LoadCtx lc = {t, &rowa, xcalloc((size_t)t->ncols + 1, sizeof(Value))};
        bool ok = bt_scan(db->pager, t->root, true, load_row, &lc);
        free(lc.vals);
        arena_free(&rowa);
        if (!ok) {
            all = false;
            break;
        }
        if (!s) snap_add(db, t->root, t->ncols, t->rows.items, t->rows.len);
    }
    all = all && d.ok && vindex_decode(db, &d, a) && dec_fts(db, &d, a) &&
          dec_order(db, &d, loaded.items, loaded.len, a) && dec_views(db, &d, a) && dec_colls(db, &d, a) &&
          dec_keycolls(db, &d, a);
    vec_free(&loaded);
    return all;
}

/* The branch list (the record of the root tree, docs/STORAGE.md
 * "Branches"): ROOT_FORMAT, count, then per branch (name, parent or NULL,
 * catalog root), main first. Files of this version hold main only. */
static void enc_branches(const Db *db, StrBuf *sb, PageNo cat) {
    enc_u32(sb, ROOT_FORMAT);
    enc_u32(sb, (uint32_t)db->branches.len);
    for (size_t i = 0; i < db->branches.len; i++) {
        const Branch *b = db->branches.items[i];
        enc_str(sb, b->name);
        enc_str(sb, b->parent);
        enc_u32(sb, i == db->cur_branch ? cat : b->cat_root);
    }
}

/* Loads the tables and vector indexes of the catalog tree cat into the
 * current branch. */
static bool load_catalog(Db *db, PageNo cat, Arena *a) {
    if (!cat) return true;
    StrBuf blob;
    sb_init(&blob);
    bool ok = bt_scan(db->pager, cat, true, grab_record, &blob) && load_all(db, &blob, a);
    sb_free(&blob);
    return ok;
}

/* d is past ROOT_FORMAT: loads every branch (main first, into the
 * current catalog; the others through branch_add + branch_use). */
static bool load_branches(Db *db, Dec *d, Arena *a) {
    uint32_t n = dec_u32(d);
    if (!d->ok || n == 0 || n > (uint32_t)(d->end - d->p)) return false;
    for (uint32_t i = 0; i < n; i++) {
        char *name = dec_str(d, a), *parent = dec_str(d, a);
        PageNo cat = dec_u32(d);
        if (!d->ok || !name) return false;
        if (i == 0) {
            if (strcmp(name, "main") != 0 || parent) return false;
        } else {
            if (!parent || branch_add(db, name, parent) < 0) return false;
            DbError err = {0};
            if (!branch_use(db, name, 0, &err)) return false;
        }
        db->cat_root = cat;
        if (!load_catalog(db, cat, a)) return false;
    }
    DbError err = {0};
    return branch_use(db, "main", 0, &err);
}

/* store_point: the record of a tree's rowid 1 (catalog or branch list). */
static bool read_record(Db *db, PageNo root, StrBuf *blob) {
    return bt_get(db->pager, root, CATALOG_ROWID, grab_record, blob);
}

bool store_point(Db *db, const char *name, int64_t rowid, Table **out) {
    *out = NULL;
    PageNo root = pager_root(db->pager), cat = root;
    StrBuf blob;
    sb_init(&blob);
    Arena a;
    arena_init(&a, 4096);
    bool ok = read_record(db, root, &blob);
    Dec d = {(const uint8_t *)blob.buf, (const uint8_t *)blob.buf + blob.len, true};
    if (ok && dec_u32(&d) == ROOT_FORMAT && d.ok) { /* branch list: main first */
        uint32_t n = dec_u32(&d);
        (void)dec_str(&d, &a);
        (void)dec_str(&d, &a);
        cat = dec_u32(&d);
        ok = d.ok && n > 0;
        sb_clear(&blob);
        ok = ok && read_record(db, cat, &blob);
    }
    d = (Dec){(const uint8_t *)blob.buf, (const uint8_t *)blob.buf + blob.len, true};
    ok = ok && dec_u32(&d) == CATALOG_FORMAT && d.ok;
    uint32_t n = ok ? dec_u32(&d) : 0;
    for (uint32_t i = 0; i < n && ok && d.ok; i++) {
        Table *t = dec_table(&d, &a);
        if (!t) {
            ok = false;
        } else if (!*out && ascii_casecmp_n(t->name, strlen(t->name), name, strlen(name)) == 0) {
            *out = t;
        } else {
            table_free(t);
        }
    }
    /* skip the vector index definitions (vindex_encode); an fts5 table
     * (listed after them) is not answered here */
    uint32_t nv = ok && *out ? dec_u32(&d) : 0;
    for (uint32_t i = 0; i < nv && d.ok; i++) {
        (void)dec_str(&d, &a);
        (void)dec_str(&d, &a);
        (void)dec_u32(&d);
        (void)dec_u8(&d);
        (void)dec_str(&d, &a);
    }
    if (ok && *out && d.p < d.end) {
        uint32_t nf = dec_u32(&d);
        for (uint32_t i = 0; i < nf && d.ok; i++) {
            const char *fname = dec_str(&d, &a);
            (void)dec_str(&d, &a);
            if (fname && ascii_casecmp_n(fname, strlen(fname), name, strlen(name)) == 0) {
                table_free(*out);
                *out = NULL;
                break;
            }
        }
    }
    ok = ok && d.ok;
    if (ok && *out && (*out)->root) {
        Arena rowa;
        arena_init(&rowa, 4096);
        LoadCtx lc = {*out, &rowa, xcalloc((size_t)(*out)->ncols + 1, sizeof(Value))};
        ok = bt_get(db->pager, (*out)->root, rowid, load_row, &lc);
        free(lc.vals);
        arena_free(&rowa);
    }
    if (!ok && *out) {
        table_free(*out);
        *out = NULL;
    }
    arena_free(&a);
    sb_free(&blob);
    return ok;
}

bool store_open(Db *db, char *errbuf, size_t errlen) {
    db->pager = pager_open(db->path, errbuf, errlen);
    if (!db->pager) return false;
    db->cat_root = 0;
    db->root_tree = 0;
    db->load_pending = true;
    if (pager_root(db->pager) == 0) return store_load(db, errbuf, errlen); /* empty: nothing to defer */
    return true;
}

bool store_load(Db *db, char *errbuf, size_t errlen) {
    if (!db->load_pending || !db->pager) return true;
    db->load_pending = false;
    PageNo root = pager_root(db->pager);
    bool ok = true;
    if (root) {
        StrBuf blob;
        sb_init(&blob);
        Arena a;
        arena_init(&a, 16 * 1024);
        ok = bt_scan(db->pager, root, true, grab_record, &blob);
        Dec d = {(const uint8_t *)blob.buf, (const uint8_t *)blob.buf + blob.len, true};
        if (ok && dec_u32(&d) == ROOT_FORMAT && d.ok) {
            db->root_tree = root;
            ok = load_branches(db, &d, &a);
        } else if (ok) {
            /* written before branches: the root is main's catalog tree */
            db->cat_root = root;
            ok = load_all(db, &blob, &a);
        }
        arena_free(&a);
        sb_free(&blob);
    }
    if (!ok) {
        snprintf(errbuf, errlen, "database file is corrupt");
        return false;
    }
    pager_load_done(db->pager);
    pager_keep_pages(db->pager, db->branches.len > 1);
    return true;
}

/* ---- commit ---- */

static int cmp_row(const void *x, const void *y) {
    int64_t a = (*(Row *const *)x)->rowid, b = (*(Row *const *)y)->rowid;
    return (a > b) - (a < b);
}

/* Keeps t's rows in rowid order (as a table scan in SQLite returns them). */
/* Sorts t's rows by rowid unless they are; rows before `from` are known
 * to be in order (true if it sorted). */
static bool sort_by_rowid(Table *t, size_t from) {
    for (size_t i = from > 1 ? from : 1; i < t->rows.len; i++) {
        if (t->rows.items[i - 1]->rowid > t->rows.items[i]->rowid) {
            qsort(t->rows.items, t->rows.len, sizeof(Row *), cmp_row);
            table_touch(t);
            return true;
        }
    }
    return false;
}

typedef VEC(Row *) RowVec;
typedef VEC(BtChange) ChangeVec;
typedef VEC(size_t) OffVec;

/* One table's part of a commit. */
typedef struct TabPlan {
    Table *t;
    struct Snap *old;   /* snapshot of t->root (NULL: none / empty) */
    PageNo root;        /* row tree in the new image */
    bool keep_old;      /* old tree changed in place: do not free it */
    RowVec added, dropped;
} TabPlan;

static int plan_by_seq(const void *a, const void *b) {
    const TabPlan *x = a, *y = b;
    return (x->t->seq > y->t->seq) - (x->t->seq < y->t->seq);
}

static void add_change(ChangeVec *cv, StrBuf *sb, OffVec *offs, const Table *t, const Row *r) {
    vec_push(offs, sb->len);
    for (int c = 0; c < t->ncols; c++) enc_value(sb, r->vals[c]);
    BtChange ch = {r->rowid, false, NULL, (uint32_t)(sb->len - offs->items[offs->len - 1])};
    vec_push(cv, ch);
}

/* Writes the changes of a dirty table: in place (copy-on-write) when few
 * rows changed, else a new tree built from all rows. The diff is counted
 * first, so each row is encoded once, for the path taken. */
static bool write_table(Pager *p, TabPlan *tp) {
    Table *t = tp->t;
    Row **o = tp->old ? tp->old->rows : NULL, **c = t->rows.items;
    size_t on = tp->old ? tp->old->n : 0, cn = t->rows.len, i = 0, j = 0;
    /* the rows the last commit wrote (in rowid order) and still holds at
     * the same places: compared as pointers, without reading the rows
     * (each read was a cache miss: ~2 ms per commit at 200k rows) */
    size_t same = 0;
    while (same < on && same < cn && o[same] == c[same]) same++;
    if (sort_by_rowid(t, same)) same = 0;
    i = j = same;
    VEC(const Row *) chg = {0}; /* per change: the new row, NULL = deleted */
    VEC(int64_t) delid = {0};    /* rowids of the deletes, in order */
    while (i < on || j < cn) {
        if (i < on && j < cn && o[i] == c[j]) { /* the same row: unchanged */
            i++;
            j++;
            continue;
        }
        if (j >= cn || (i < on && o[i]->rowid < c[j]->rowid)) {
            vec_push(&chg, NULL);
            vec_push(&delid, o[i]->rowid);
            vec_push(&tp->dropped, o[i++]);
        } else if (i >= on || c[j]->rowid < o[i]->rowid) {
            vec_push(&chg, c[j]);
            vec_push(&tp->added, c[j++]);
        } else {
            if (o[i] != c[j]) {
                vec_push(&chg, c[j]);
                vec_push(&tp->dropped, o[i]);
                vec_push(&tp->added, c[j]);
            }
            i++;
            j++;
        }
    }
    ChangeVec cv = {0};
    OffVec offs = {0};
    StrBuf sb;
    sb_init(&sb);
    bool ok = true;
    tp->root = t->root;
    if (chg.len == 0) {
        /* nothing changed */
    } else if (t->root && tp->old && chg.len <= cn / 4 + 16) {
        size_t d = 0;
        for (size_t k = 0; k < chg.len; k++) {
            if (chg.items[k]) {
                add_change(&cv, &sb, &offs, t, chg.items[k]);
            } else {
                BtChange ch = {delid.items[d++], true, NULL, 0};
                vec_push(&cv, ch);
                vec_push(&offs, sb.len);
            }
        }
        for (size_t k = 0; k < cv.len; k++)
            if (!cv.items[k].del) cv.items[k].data = (const uint8_t *)sb.buf + offs.items[k];
        ok = bt_apply(p, t->root, cv.items, cv.len, &tp->root);
        tp->keep_old = true;
    } else {
        /* rebuild: all rows, already in rowid order (sort_by_rowid),
         * encoded and appended in chunks of ~32 MB (a whole table encoded
         * at once took as much memory again as its rows: 1M vectors of
         * 384 floats did not fit in 7 GB) */
        enum { CHUNK_BYTES = 32 << 20 };
        PageNo root = 0;
        size_t k = 0;
        while (k < cn && ok) {
            cv.len = 0;
            offs.len = 0;
            sb_clear(&sb);
            while (k < cn && (cv.len == 0 || sb.len < CHUNK_BYTES)) add_change(&cv, &sb, &offs, t, c[k++]);
            for (size_t x = 0; x < cv.len; x++) cv.items[x].data = (const uint8_t *)sb.buf + offs.items[x];
            ok = bt_apply(p, root, cv.items, cv.len, &root);
        }
        tp->root = root;
    }
    vec_free(&chg);
    vec_free(&delid);
    vec_free(&cv);
    vec_free(&offs);
    sb_free(&sb);
    return ok;
}

static bool in_plans(const TabPlan *tp, size_t n, PageNo root) {
    for (size_t i = 0; i < n; i++)
        if (tp[i].root == root || (tp[i].keep_old && tp[i].t->root == root)) return true;
    return false;
}

/* Some table of a branch other than the current one has tree root. */
static bool root_in_other_branch(Db *db, PageNo root) {
    for (size_t b = 0; b < db->branches.len; b++) {
        if (b == db->cur_branch) continue;
        size_t it = 0;
        const HmEntry *e;
        while (hm_next(&db->branches.items[b]->cat.tables, &it, &e))
            if (((Table *)e->value)->root == root) return true;
    }
    return false;
}

/* After a durable commit: tables take their new roots, snapshots follow.
 * A snapshot another branch's table still has stays as it is. */
static void commit_done(Db *db, TabPlan *tp, size_t k, PageNo cat, PageNo root) {
    db->cat_root = cat;
    db->root_tree = root;
    bool many = db->branches.len > 1;
    for (size_t i = 0; i < db->snaps.len; i++) db->snaps.items[i]->used = db->snaps.items[i]->handed = false;
    VEC(struct Snap *) next = {0};
    for (size_t i = 0; i < k; i++) {
        TabPlan *x = &tp[i];
        if (x->old) x->old->used = true;
        if (!x->t->dirty || (x->old && x->root == x->old->root)) {
            if (x->old) vec_push(&next, x->old);
            x->t->dirty = false;
            continue;
        }
        bool shared = x->old && many && root_in_other_branch(db, x->old->root);
        if (shared) {
            /* the old snapshot keeps its refs; the new one takes its own */
            for (size_t r = 0; r < x->t->rows.len; r++) x->t->rows.items[r]->refs++;
            vec_push(&next, x->old);
        } else {
            /* refs move from the old snapshot to the new one: only the
             * rows that came or went change counts */
            for (size_t r = 0; r < x->added.len; r++) x->added.items[r]->refs++;
            for (size_t r = 0; r < x->dropped.len; r++) row_unref(x->dropped.items[r]);
        }
        if (x->root) {
            struct Snap *s = xcalloc(1, sizeof *s);
            s->root = x->root;
            s->ncols = x->t->ncols;
            s->n = x->t->rows.len;
            s->rows = xmalloc(sizeof(Row *) * (s->n + 1));
            if (s->n) memcpy(s->rows, x->t->rows.items, sizeof(Row *) * s->n);
            vec_push(&next, s);
        } else if (shared) {
            /* no new tree: drop the refs taken above */
            for (size_t r = 0; r < x->t->rows.len; r++) row_unref(x->t->rows.items[r]);
        }
        if (x->old && !shared) x->old->handed = true;
        x->t->root = x->root;
        x->t->dirty = false;
    }
    for (size_t i = 0; i < db->snaps.len; i++) {
        struct Snap *s = db->snaps.items[i];
        if (s->handed) snap_free(s, false);
        else if (s->used) continue; /* in next */
        else if (many && root_in_other_branch(db, s->root)) vec_push(&next, s);
        else snap_free(s, true); /* table dropped */
    }
    vec_free(&db->snaps);
    db->snaps.items = next.items;
    db->snaps.len = next.len;
    db->snaps.cap = next.cap;
    db->dirty = false;
}

/* Only the meta refers to the branch list tree: freed even while pages
 * are kept for several branches. */
static bool free_root_tree(Db *db) {
    pager_keep_pages(db->pager, false);
    bool ok = bt_free(db->pager, db->root_tree);
    pager_keep_pages(db->pager, db->branches.len > 1);
    return ok;
}

/* The creation order after the fts5 part (see dec_order). */
static void enc_order(Db *db, StrBuf *sb, const TabPlan *tp, size_t k) {
    enc_u32(sb, (uint32_t)k);
    for (size_t i = 0; i < k; i++) {
        const Table *t = tp[i].t;
        enc_i64(sb, (int64_t)t->seq);
        enc_u32(sb, (uint32_t)t->keys.len);
        for (size_t j = 0; j < t->keys.len; j++) enc_i64(sb, (int64_t)t->keys.items[j].seq);
        enc_u32(sb, (uint32_t)t->indexes.len);
        for (size_t j = 0; j < t->indexes.len; j++) enc_i64(sb, (int64_t)t->indexes.items[j].seq);
    }
    vindex_encode_order(db, sb);
}

/* After the creation order: (name, CREATE VIEW text) per view (files
 * written before views end before it). */
static void enc_views(StrBuf *sb, const TabPlan *tp, size_t k) {
    uint32_t n = 0;
    for (size_t i = 0; i < k; i++) n += tp[i].t->view_sql != NULL;
    enc_u32(sb, n);
    for (size_t i = 0; i < k; i++) {
        if (!tp[i].t->view_sql) continue;
        enc_str(sb, tp[i].t->name);
        enc_str(sb, tp[i].t->view_sql);
    }
}

/* After the views: per table with a column collation, (name, ncols,
 * one byte per column). */
static void enc_colls(StrBuf *sb, const TabPlan *tp, size_t k) {
    uint32_t n = 0;
    for (size_t i = 0; i < k; i++) {
        bool any = false;
        for (int c = 0; c < tp[i].t->ncols; c++) any = any || tp[i].t->cols[c].coll;
        n += any;
    }
    enc_u32(sb, n);
    for (size_t i = 0; i < k; i++) {
        const Table *t = tp[i].t;
        bool any = false;
        for (int c = 0; c < t->ncols; c++) any = any || t->cols[c].coll;
        if (!any) continue;
        enc_str(sb, t->name);
        enc_u32(sb, (uint32_t)t->ncols);
        for (int c = 0; c < t->ncols; c++) enc_u8(sb, (uint8_t)t->cols[c].coll);
    }
}

/* After the column collations: keys and indexes with a COLLATE of their
 * own: (table, 0 key / 1 index, position, n, n × (collation + 1, 0 =
 * the column's)). */
static void enc_keycolls(StrBuf *sb, const TabPlan *tp, size_t k) {
    uint32_t n = 0;
    for (int pass = 0; pass < 2; pass++) {
        if (pass) enc_u32(sb, n);
        for (size_t i = 0; i < k; i++) {
            const Table *t = tp[i].t;
            for (int which = 0; which < 2; which++) {
                const TableKey *keys = which ? t->indexes.items : t->keys.items;
                size_t len = which ? t->indexes.len : t->keys.len;
                for (size_t x = 0; x < len; x++) {
                    if (!keys[x].colls) continue;
                    if (!pass) {
                        n++;
                        continue;
                    }
                    enc_str(sb, t->name);
                    enc_u8(sb, (uint8_t)which);
                    enc_u32(sb, (uint32_t)x);
                    enc_u32(sb, (uint32_t)keys[x].n);
                    for (int j = 0; j < keys[x].n; j++) enc_u8(sb, (uint8_t)(keys[x].colls[j] + 1));
                }
            }
        }
    }
}

/* After the vector indexes: (name, CREATE VIRTUAL TABLE text) per fts5 table. */
static void enc_fts(StrBuf *sb, const TabPlan *tp, size_t k) {
    uint32_t n = 0;
    for (size_t i = 0; i < k; i++) n += tp[i].t->fts != NULL;
    enc_u32(sb, n);
    for (size_t i = 0; i < k; i++) {
        if (!tp[i].t->fts) continue;
        enc_str(sb, tp[i].t->name);
        enc_str(sb, tp[i].t->fts->sql);
    }
}

bool store_commit(Db *db, DbError *err) {
    if (!db->pager || !db->dirty) return true;
    Pager *p = db->pager;
    const Branch *cb = db->branches.items[db->cur_branch];
    pager_set_owner(p, cb->id, cb->fork_seq);
    bool many = db->branches.len > 1;
    size_t n = db->catalog.tables.len, k = 0, it = 0;
    TabPlan *tp = xcalloc(n + 1, sizeof(TabPlan));
    const HmEntry *he;
    bool ok = true;
    while (hm_next(&db->catalog.tables, &it, &he)) {
        TabPlan *x = &tp[k++];
        x->t = he->value;
        x->old = x->t->root ? snap_find(db, x->t->root) : NULL;
        x->root = x->t->root;
        if (ok && x->t->dirty) ok = write_table(p, x);
    }
    PageNo cat = 0, root = 0;
    if (ok) {
        /* trees no current table uses any more (dropped or rebuilt); with
         * several branches the pager frees only pages of this branch
         * written since its last fork (others may be shared) */
        for (size_t i = 0; i < db->snaps.len && ok; i++) {
            PageNo old = db->snaps.items[i]->root;
            if (!in_plans(tp, k, old) && !(many && root_in_other_branch(db, old))) ok = bt_free(p, old);
        }
        if (ok && db->cat_root) ok = bt_free(p, db->cat_root);
        StrBuf sb;
        sb_init(&sb);
        enc_u32(&sb, CATALOG_FORMAT);
        enc_u32(&sb, (uint32_t)k);
        qsort(tp, k, sizeof *tp, plan_by_seq); /* load order = creation order */
        for (size_t i = 0; i < k; i++) enc_table(&sb, tp[i].t, tp[i].root);
        vindex_encode(db, &sb);
        enc_fts(&sb, tp, k);
        enc_order(db, &sb, tp, k);
        enc_views(&sb, tp, k);
        enc_colls(&sb, tp, k);
        enc_keycolls(&sb, tp, k);
        BtChange ch = {CATALOG_ROWID, false, (const uint8_t *)sb.buf, (uint32_t)sb.len};
        ok = ok && bt_apply(p, 0, &ch, 1, &cat);
        /* then the branch list naming the new catalog: the meta's root */
        sb_clear(&sb);
        enc_branches(db, &sb, cat);
        if (ok && db->root_tree) ok = free_root_tree(db);
        BtChange rc = {CATALOG_ROWID, false, (const uint8_t *)sb.buf, (uint32_t)sb.len};
        ok = ok && bt_apply(p, 0, &rc, 1, &root) && pager_commit(p, root);
        sb_free(&sb);
    }
    if (ok) {
        commit_done(db, tp, k, cat, root);
    } else {
        pager_rollback(p);
        db_error(err, "internal_error", ERR_AT_STATEMENT, "cannot write the database file");
    }
    for (size_t i = 0; i < k; i++) {
        vec_free(&tp[i].added);
        vec_free(&tp[i].dropped);
    }
    free(tp);
    return ok;
}

void store_forget(Db *db) { db->dirty = false; }

bool store_write_branches(Db *db, DbError *err) {
    if (!db->pager) return true;
    Pager *p = db->pager;
    StrBuf sb;
    sb_init(&sb);
    enc_branches(db, &sb, db->cat_root);
    PageNo root = 0;
    bool ok = !db->root_tree || free_root_tree(db);
    BtChange rc = {CATALOG_ROWID, false, (const uint8_t *)sb.buf, (uint32_t)sb.len};
    ok = ok && bt_apply(p, 0, &rc, 1, &root) && pager_commit(p, root);
    sb_free(&sb);
    if (!ok) {
        pager_rollback(p);
        db_error(err, "internal_error", ERR_AT_STATEMENT, "cannot write the database file");
        return false;
    }
    db->root_tree = root;
    pager_keep_pages(p, db->branches.len > 1);
    return true;
}

static bool visit_none(void *ud, int64_t rowid, const uint8_t *data, uint32_t len) {
    (void)ud, (void)rowid, (void)data, (void)len;
    return true;
}

static bool root_live(Db *db, PageNo root) {
    for (size_t b = 0; b < db->branches.len; b++) {
        HashMap *tables = b == db->cur_branch ? &db->catalog.tables : &db->branches.items[b]->cat.tables;
        size_t it = 0;
        const HmEntry *e;
        while (hm_next(tables, &it, &e))
            if (((Table *)e->value)->root == root) return true;
    }
    if (db->in_txn) { /* tables as of BEGIN (a DROP TABLE may roll back) */
        size_t it = 0;
        const HmEntry *e;
        while (hm_next(&db->snap_tables, &it, &e))
            if (((Table *)e->value)->root == root) return true;
    }
    return false;
}

void store_sweep(Db *db) {
    if (!db->pager) return;
    Pager *p = db->pager;
    /* snapshots of trees no table has any more (a dropped branch's) */
    size_t o = 0;
    for (size_t i = 0; i < db->snaps.len; i++) {
        struct Snap *s = db->snaps.items[i];
        if (root_live(db, s->root)) db->snaps.items[o++] = s;
        else snap_free(s, true);
    }
    db->snaps.len = o;
    pager_sweep_begin(p);
    bool ok = !db->root_tree || bt_scan(p, db->root_tree, true, visit_none, NULL);
    for (size_t b = 0; b < db->branches.len && ok; b++) {
        PageNo cat = b == db->cur_branch ? db->cat_root : db->branches.items[b]->cat_root;
        if (cat) ok = bt_scan(p, cat, true, visit_none, NULL);
    }
    /* every committed table tree has a snapshot (or shares one's root) */
    for (size_t i = 0; i < db->snaps.len && ok; i++) ok = bt_scan(p, db->snaps.items[i]->root, true, visit_none, NULL);
    if (ok) pager_load_done(p);
    else pager_sweep_abort(p); /* unreadable page: free nothing */
    pager_keep_pages(p, db->branches.len > 1);
}

void store_close(Db *db) {
    if (db->pager) pager_close(db->pager);
    db->pager = NULL;
    for (size_t i = 0; i < db->snaps.len; i++) snap_free(db->snaps.items[i], true);
    vec_free(&db->snaps);
}
