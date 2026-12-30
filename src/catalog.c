#include "catalog.h"
#include "keyidx.h"
#include "error.h"
#include "colindex.h"
#include "xvals.h"
#include "bigmem.h"
#include "cacheset.h"
#include "fts.h"
#include "rowmem.h"
#include "rows.h"

#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

int *key_colls_dup(const int *colls, int n) {
    if (!colls || n <= 0) return NULL;
    int *c = xmalloc(sizeof(int) * (size_t)(n + 1));
    memcpy(c, colls, sizeof(int) * (size_t)n);
    return c;
}

bool *key_desc_dup(const bool *desc, int n) {
    bool any = false;
    for (int i = 0; desc && i < n; i++) any |= desc[i];
    if (!any) return NULL;
    bool *d = xmalloc(sizeof(bool) * (size_t)(n + 1));
    memcpy(d, desc, sizeof(bool) * (size_t)n);
    return d;
}

void table_key_free(TableKey *k) {
    free(k->cols);
    free(k->colls);
    free(k->desc);
    free(k->name);
    free(k->sql);
}

void trigger_clear(Trigger *t) {
    free(t->name);
    free(t->sql);
    free(t->on);
}

void fkey_clear(ForeignKey *f) {
    for (int i = 0; f->to && i < f->n; i++) free(f->to[i]);
    free(f->to);
    free(f->cols);
    free(f->parent);
}

bool rows_threaded;

void table_free(Table *t) {
    if (__atomic_sub_fetch(&t->refs, 1, __ATOMIC_ACQ_REL) > 0) return;
    cte_gen_free(t->gen);
    cte_gen_free(t->again);
    free(t->view_sql);
    free(t->sql);
    rows_free(t);
    colidx_free_all(t->colidx);
    xvals_free(t->xvals);
    for (int i = 0; i < t->nkeyidx; i++) keyidx_free(&t->keyidx[i]);
    free(t->keyidx);
    cacheset_release(t->caches);
    free(t->notes);
    for (int i = 0; i < t->ncols; i++) {
        free(t->cols[i].name);
        free(t->cols[i].decl_type);
        free(t->cols[i].default_sql);
        free(t->cols[i].fill);
        free(t->cols[i].gen_sql);
        free(t->cols[i].gen_model);
        free(t->cols[i].gen_fp);
    }
    free(t->cols);
    for (size_t i = 0; i < t->keys.len; i++) table_key_free(&t->keys.items[i]);
    vec_free(&t->keys);
    for (size_t i = 0; i < t->indexes.len; i++) table_key_free(&t->indexes.items[i]);
    vec_free(&t->indexes);
    for (size_t i = 0; i < t->xindexes.len; i++) {
        free(t->xindexes.items[i].name);
        free(t->xindexes.items[i].sql);
    }
    vec_free(&t->xindexes);
    for (size_t i = 0; i < t->triggers.len; i++) trigger_clear(&t->triggers.items[i]);
    vec_free(&t->triggers);
    for (size_t i = 0; i < t->fkeys.len; i++) fkey_clear(&t->fkeys.items[i]);
    vec_free(&t->fkeys);
    for (size_t i = 0; i < t->auto_keys.len; i++) table_key_free(&t->auto_keys.items[i]);
    vec_free(&t->auto_keys);
    for (int i = 0; i < t->nchecks; i++) free(t->checks[i].sql);
    free(t->checks);
    fts_table_free(t->fts);
    vec_free(&t->log);
    if (t->tree && __atomic_sub_fetch(&t->tree->refs, 1, __ATOMIC_ACQ_REL) == 0) free(t->tree);
    if (t->mapped) munmap(t->mapped, t->mapped_len); /* (after the caches, which held its rows) */
    free(t->name);
    free(t);
}

/* ---- changes on their way to the file ---- */

static pthread_mutex_t tree_mu = PTHREAD_MUTEX_INITIALIZER;

void table_tree_lock(void) { pthread_mutex_lock(&tree_mu); }
void table_tree_unlock(void) { pthread_mutex_unlock(&tree_mu); }

void table_set_uid(Table *t, uint64_t uid) {
    t->uid = uid;
    t->tree = xcalloc(1, sizeof *t->tree);
    t->tree->refs = 1;
    table_log_all(t);
}

bool table_changed(const Table *t) {
    if (!t->tree) return false;
    table_tree_lock();
    bool c = t->tree->flushed < t->log_from + t->log.len;
    table_tree_unlock();
    return c;
}

/* Are the rows in the log the last ones of a table that is in the file, all
 * of them added behind it? (Its tree only grows by them.) */
static bool log_added(const Table *t) {
    const size_t n = t->log.len;
    table_tree_lock();
    const bool filed = t->tree && t->tree->root && t->tree->flushed >= t->log_all;
    table_tree_unlock();
    if (!filed || n >= t->rows.len || t->unsorted) return false;
    for (size_t i = 0; i < n; i++) {
        if (t->rows.items[t->rows.len - n + i]->rowid != t->log.items[i]) return false;
    }
    return t->rows.items[t->rows.len - n - 1]->rowid < t->log.items[0];
}

void table_log_(Table *t, int64_t rowid, bool added) {
    vec_push(&t->log, rowid);
    if (t->log.len <= 1024 || t->log.len <= t->rows.len / 4 + 16 || t->partial || t->log.len < t->log_look) return;
    if (added && log_added(t)) t->log_look = 2 * t->log.len; /* (else rows may be gone from the table that it still points to) */
    else table_log_all(t);
}

void table_log_all(Table *t) {
    if (!t->tree) return;
    t->log_from += t->log.len + 1; /* (this change has a number too) */
    t->log_all = t->log_from;
    t->log_look = 0;
    vec_free(&t->log);
}

/* What c, a copy of t, needs to know for its commit. */
static void copy_file_state(Table *c, Table *t) {
    table_tree_lock();
    c->uid = t->uid;
    c->root = t->root;
    c->root_gen = t->root_gen;
    c->root_rows = t->root_rows;
    c->mem_gen = __atomic_load_n(&t->mem_gen, __ATOMIC_ACQUIRE);
    c->cold = table_cold(t);
    c->def_hash = t->def_hash;
    c->tree = t->tree;
    c->log_from = t->log_from;
    c->log_all = t->log_all;
    if (t->tree) {
        __atomic_add_fetch(&t->tree->refs, 1, __ATOMIC_RELAXED);
        size_t done = t->tree->flushed > t->log_from ? (size_t)(t->tree->flushed - t->log_from) : 0;
        if (done > t->log.len) done = t->log.len;
        c->log_from += done;
        size_t n = t->log.len - done;
        if (n) {
            vec_reserve(&c->log, n);
            memcpy(c->log.items, t->log.items + done, sizeof(int64_t) * n);
            c->log.len = n;
        }
    }
    table_tree_unlock();
}

/* Creation order of tables and indexes; files keep the numbers. */
static uint64_t object_seq;

uint64_t catalog_next_seq(void) { return __atomic_add_fetch(&object_seq, 1, __ATOMIC_RELAXED); }

void catalog_seen_seq(uint64_t seq) {
    uint64_t old = __atomic_load_n(&object_seq, __ATOMIC_RELAXED);
    while (seq > old && !__atomic_compare_exchange_n(&object_seq, &old, seq, true, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
    }
}

Table *table_new(const char *name) {
    Table *t = xcalloc(1, sizeof(Table));
    t->refs = 1;
    t->seq = catalog_next_seq();
    /* versions of different Table objects never meet: a cache synced to one
     * (vector indexes live outside it) is never taken for another's */
    t->version = t->seq << 32;
    static uint64_t births;
    t->birth = __atomic_add_fetch(&births, 1, __ATOMIC_RELAXED);
    t->name = xstrndup(name, strlen(name));
    t->ipk = -1;
    return t;
}

void catalog_init(Catalog *c) { hm_init(&c->tables, true); }

void catalog_free(Catalog *c) {
    size_t it = 0;
    const HmEntry *e;
    while (hm_next(&c->tables, &it, &e)) table_free(e->value);
    hm_free(&c->tables);
}

Table *catalog_find(Catalog *c, const char *name) {
    void *v = NULL;
    return hm_get(&c->tables, name, strlen(name), &v) ? v : NULL;
}

Table *catalog_create(Catalog *c, const char *name) {
    Table *t = table_new(name);
    hm_put(&c->tables, name, strlen(name), t);
    return t;
}

void catalog_detach(Catalog *c, const char *name) { hm_remove(&c->tables, name, strlen(name), NULL); }

void catalog_put(Catalog *c, Table *t) { hm_put(&c->tables, t->name, strlen(t->name), t); }

static char *dup_or_null(const char *s) { return s ? xstrndup(s, strlen(s)) : NULL; }

static void clone_keys(TableKey **dst, size_t *dlen, size_t *dcap, const TableKey *src, size_t n) {
    *dst = n ? xmalloc(sizeof(TableKey) * n) : NULL;
    *dlen = *dcap = n;
    for (size_t i = 0; i < n; i++) {
        (*dst)[i] = src[i];
        (*dst)[i].cols = xmalloc(sizeof(int) * (size_t)(src[i].n + 1));
        memcpy((*dst)[i].cols, src[i].cols, sizeof(int) * (size_t)src[i].n);
        (*dst)[i].colls = key_colls_dup(src[i].colls, src[i].n);
        (*dst)[i].desc = key_desc_dup(src[i].desc, src[i].n);
        (*dst)[i].name = dup_or_null(src[i].name);
        (*dst)[i].sql = dup_or_null(src[i].sql);
    }
}

/* The definition of t and its place in the file. */
static Table *copy_def(Table *t) {
    Table *c = table_new(t->name);
    c->ncols = t->ncols;
    c->cols = xmalloc(sizeof(Column) * (size_t)(t->ncols + 1));
    for (int i = 0; i < t->ncols; i++) {
        memcpy(&c->cols[i], &t->cols[i], offsetof(Column, searched));
        c->cols[i].searched = __atomic_load_n(&t->cols[i].searched, __ATOMIC_RELAXED); /* (others may be reading t) */
        c->cols[i].alike = __atomic_load_n(&t->cols[i].alike, __ATOMIC_RELAXED);
        c->cols[i].found = __atomic_load_n(&t->cols[i].found, __ATOMIC_RELAXED);
        c->cols[i].name = dup_or_null(t->cols[i].name);
        c->cols[i].decl_type = dup_or_null(t->cols[i].decl_type);
        c->cols[i].default_sql = dup_or_null(t->cols[i].default_sql);
        c->cols[i].fill = t->cols[i].fill ? column_fill(*t->cols[i].fill) : NULL;
        c->cols[i].gen_sql = dup_or_null(t->cols[i].gen_sql);
        c->cols[i].gen_model = dup_or_null(t->cols[i].gen_model);
        c->cols[i].gen_fp = dup_or_null(t->cols[i].gen_fp);
    }
    c->last_rowid = t->last_rowid;
    c->seq = t->seq;
    copy_file_state(c, t);
    c->ipk = t->ipk;
    c->ipk_conflict = t->ipk_conflict;
    c->conflicts = t->conflicts;
    clone_keys(&c->keys.items, &c->keys.len, &c->keys.cap, t->keys.items, t->keys.len);
    clone_keys(&c->indexes.items, &c->indexes.len, &c->indexes.cap, t->indexes.items, t->indexes.len);
    for (size_t i = 0; i < t->xindexes.len; i++) {
        XIndex x = t->xindexes.items[i];
        x.name = dup_or_null(x.name);
        x.sql = dup_or_null(x.sql);
        vec_push(&c->xindexes, x);
    }
    for (size_t i = 0; i < t->triggers.len; i++) {
        Trigger x = t->triggers.items[i];
        x.name = dup_or_null(x.name);
        x.sql = dup_or_null(x.sql);
        x.on = dup_or_null(x.on);
        vec_push(&c->triggers, x);
    }
    for (size_t i = 0; i < t->fkeys.len; i++) {
        const ForeignKey *f = &t->fkeys.items[i];
        ForeignKey x = *f;
        x.cols = xmalloc(sizeof *x.cols * (size_t)f->n);
        memcpy(x.cols, f->cols, sizeof *x.cols * (size_t)f->n);
        x.parent = dup_or_null(f->parent);
        x.to = f->to ? xmalloc(sizeof *x.to * (size_t)f->n) : NULL;
        for (int k = 0; f->to && k < f->n; k++) x.to[k] = dup_or_null(f->to[k]);
        vec_push(&c->fkeys, x);
    }
    c->nchecks = t->nchecks;
    c->checks = t->nchecks ? xmalloc(sizeof *c->checks * (size_t)t->nchecks) : NULL;
    for (int i = 0; i < t->nchecks; i++) c->checks[i] = (TableCheck){dup_or_null(t->checks[i].sql), t->checks[i].col};
    c->fts = fts_table_clone(t->fts);
    c->view_sql = dup_or_null(t->view_sql);
    if (t->strict) table_set_strict(c, NULL);
    c->autoinc = t->autoinc;
    c->norowid = t->norowid;
    c->sql = dup_or_null(t->sql);
    c->temp = t->temp;
    return c;
}

Table *table_clone(Table *t) {
    Table *c = copy_def(t);
    rows_share(t, c);
    c->caches = cacheset_share(t);
    colidx_clone(c, t);
    xvals_clone(c, t);
    notes_clone(c, t);
    if (__atomic_load_n(&t->ord_version, __ATOMIC_ACQUIRE) == t->version) {
        c->ord = t->ord;
        c->ord_version = c->version;
    }
    c->ki_hits = t->ki_hits;
    c->ki_declined = t->ki_declined;
    c->ki_built = t->ki_built;
    return c;
}

Table *table_shell(Table *t) {
    Table *c = copy_def(t);
    c->cold = true;
    c->mem_gen = 0;
    return c;
}

void catalog_drop(Catalog *c, const char *name) {
    void *v = NULL;
    if (hm_remove(&c->tables, name, strlen(name), &v)) table_free(v);
}

int table_find_column(const Table *t, const char *name) {
    size_t n = strlen(name);
    for (int i = 0; i < t->ncols; i++) {
        const char *cn = t->cols[i].name;
        if (ascii_casecmp_n(cn, strlen(cn), name, n) == 0) return i;
    }
    return -1;
}

static size_t payload_size(Value v) {
    if (v.type == VT_TEXT || v.type == VT_BLOB) return v.n;
    if (v.type == VT_VECTOR) return (size_t)v.n * sizeof(float);
    return 0;
}

Value *column_fill(Value v) {
    if (v.type == VT_NULL) return NULL;
    const size_t n = payload_size(v);
    Value *f = xmalloc(sizeof *f + n + 1);
    *f = v;
    if (v.type == VT_TEXT || v.type == VT_BLOB) {
        if (n) memcpy(f + 1, v.u.s, n);
        f->u.s = (const char *)(f + 1);
    }
    return f;
}

void table_add_column(Table *t, const char *name, const char *decl_type) {
    t->cols = xrealloc(t->cols, sizeof(Column) * (size_t)(t->ncols + 1));
    Column *c = &t->cols[t->ncols++];
    memset(c, 0, sizeof *c);
    c->name = xstrndup(name, strlen(name));
    /* (SQLite knows these types as such, and shows them so however they are written) */
    static const char *const known[] = {"ANY", "BLOB", "INT", "INTEGER", "REAL", "TEXT"};
    for (size_t i = 0; i < sizeof known / sizeof *known; i++) {
        if (ascii_casecmp_n(decl_type, strlen(decl_type), known[i], strlen(known[i])) == 0) decl_type = known[i];
    }
    c->decl_type = xstrndup(decl_type, strlen(decl_type));
    c->aff = affinity_of_type(decl_type);
    c->vec_dims = 0;
    c->not_null = false;
    c->default_sql = NULL;
    c->fill = NULL;
    c->gen_sql = NULL;
    c->gen_stored = false;
    c->gen_model = NULL;
    c->gen_fp = NULL;
    if (ascii_casecmp_n(decl_type, strlen(decl_type) < 6 ? strlen(decl_type) : 6, "VECTOR", 6) == 0) {
        const char *p = strchr(decl_type, '(');
        c->vec_dims = p ? atoi(p + 1) : 0;
        c->aff = AFF_NONE;
    }
}

Row *row_new_bulk(RowBulk *b, const Table *t, const Value *vals, int64_t rowid) {
    size_t head = sizeof(Row) + sizeof(Value) * (size_t)t->ncols;
    size_t total = head;
    for (int i = 0; i < t->ncols; i++) { /* (a mapped table's vectors stay in the mapping: read_vectors) */
        if (!(t->mapped && vals[i].type == VT_VECTOR)) total += payload_size(vals[i]) + 8;
    }
    Row *r = b ? row_bulk_space(b, total) : row_space(total);
    char *p = (char *)r + head;
    for (int i = 0; i < t->ncols; i++) {
        Value v = vals[i];
        size_t n = payload_size(v);
        if (v.type == VT_TEXT || v.type == VT_BLOB || (v.type == VT_VECTOR && !t->mapped)) {
            /* keep floats aligned */
            p = (char *)(((uintptr_t)p + 7) & ~(uintptr_t)7);
            if (n) memcpy(p, v.type == VT_VECTOR ? (const void *)v.u.v : (const void *)v.u.s, n);
            if (v.type == VT_VECTOR) v.u.v = (const float *)p;
            else v.u.s = p;
            p += n;
        }
        r->vals[i] = v;
    }
    r->rowid = rowid;
    r->refs = 1;
    return r;
}

Row *row_new(const Table *t, const Value *vals, int64_t rowid) { return row_new_bulk(NULL, t, vals, rowid); }

void table_insert(Table *t, const Value *vals) {
    table_insert_rowid(t, vals, t->last_rowid + 1);
}

static _Thread_local bool sort_pending;

void table_mark_unsorted(Table *t, size_t sorted) {
    if (!t->unsorted || sorted < t->sorted_len) t->sorted_len = sorted;
    t->unsorted = true;
    sort_pending = true;
}

bool table_sort_pending(void) {
    bool p = sort_pending;
    sort_pending = false;
    return p;
}

static int cmp_rowid(const void *x, const void *y) {
    int64_t a = (*(Row *const *)x)->rowid, b = (*(Row *const *)y)->rowid;
    return (a > b) - (a < b);
}

/* The rows from position m on, in any order, into the sorted ones before
 * them. */
static void merge_tail(Row **rows, size_t m, size_t n) {
    const size_t k = n - m;
    Row **tail = xmalloc(sizeof(Row *) * k);
    memcpy(tail, rows + m, sizeof(Row *) * k);
    size_t up = 1;
    while (up < k && tail[up - 1]->rowid < tail[up]->rowid) up++;
    if (up < k) qsort(tail, k, sizeof(Row *), cmp_rowid);
    if (k > m / 16) {
        for (size_t i = m, j = k; j > 0;) {
            const bool old = i > 0 && rows[i - 1]->rowid > tail[j - 1]->rowid;
            rows[i + j - 1] = old ? rows[i - 1] : tail[j - 1];
            i -= old, j -= !old;
        }
        free(tail);
        return;
    }
    size_t end = m; /* rows [0, end) are not moved yet */
    for (size_t i = k; i-- > 0;) {
        size_t lo = 0, hi = end;
        while (lo < hi) {
            const size_t mid = lo + (hi - lo) / 2;
            if (rows[mid]->rowid < tail[i]->rowid) lo = mid + 1;
            else hi = mid;
        }
        memmove(rows + lo + i + 1, rows + lo, sizeof(Row *) * (end - lo));
        rows[lo + i] = tail[i];
        end = lo;
    }
    free(tail);
}

void table_sort_rows(Table *t) {
    if (!t->unsorted) return;
    t->unsorted = false;
    const size_t n = t->rows.len;
    size_t m = t->sorted_len < n ? t->sorted_len : 0;
    size_t i = m ? m : 1;
    while (i < n && t->rows.items[i - 1]->rowid < t->rows.items[i]->rowid) i++;
    if (i < n) {
        const uint64_t v0 = t->version;
        keys_settle(t);
        rows_writable(t);
        if (m) merge_tail(t->rows.items, m, n);
        else qsort(t->rows.items, n, sizeof(Row *), cmp_rowid); /* rowids are unique */
        table_touch(t);
        keys_carry(t, v0);
    }
    t->ord = true;
    t->ord_version = t->version;
}

void table_insert_rowid(Table *t, const Value *vals, int64_t rowid) { table_insert_bulk(NULL, t, vals, rowid); }

void table_insert_bulk(RowBulk *b, Table *t, const Value *vals, int64_t rowid) {
    bool first = t->rows.len == 0;
    uint64_t v0 = t->version;
    bool last = !t->rows.len || t->rows.items[t->rows.len - 1]->rowid < rowid;
    if (!last) table_mark_unsorted(t, t->rows.len);
    /* (no rows are in rowid order: table_touch_ordered carries that through
     * the appends, and a lookup by rowid need not read them all to see it) */
    if (first && first_use_ahead()) {
        t->ord = true;
        t->ord_version = t->version;
    }
    rows_push(t, row_new_bulk(b, t, vals, rowid));
    if (t->uid) table_log_(t, rowid, true);
    if (last) table_touch_grown(t, 1);
    else table_touch(t);
    for (int i = 0; i < t->nkeyidx; i++) { /* an appended row: the key lookups stay valid (it is indexed when next wanted) */
        if (t->keyidx[i].version == v0) t->keyidx[i].version = t->version;
    }
    if (last) colidx_carry(t, v0); /* … and so do the positions of column indexes */
    /* the largest rowid in use, also when negative (SQLite: next = largest
     * + 1, 1 in an empty table) */
    if ((first && !t->autoinc) || rowid > t->last_rowid) t->last_rowid = rowid;
}

int64_t table_top_rowid(const Table *t) { return t->rows.len || t->autoinc || table_cold(t) || t->partial ? t->last_rowid : 0; }

void table_reset_last_rowid(Table *t) {
    if (t->partial && !t->autoinc) {
        t->last_unsure = true; /* (cold_write_settle looks at the file, too) */
        return;
    }
    const size_t n = t->rows.len, m0 = t->unsorted ? t->sorted_len : n; /* rows [0, m0) are in rowid order */
    int64_t m = m0 ? t->rows.items[m0 - 1]->rowid : 0;
    for (size_t r = m0; r < n; r++) {
        if (r == 0 || t->rows.items[r]->rowid > m) m = t->rows.items[r]->rowid;
    }
    if (!t->autoinc || m > t->last_rowid) t->last_rowid = m; /* (AUTOINCREMENT: the largest ever, never used again) */
}

static bool contains_ci(const char *s, const char *sub) {
    size_t n = strlen(s), m = strlen(sub);
    for (size_t i = 0; i + m <= n; i++) {
        if (ascii_casecmp_n(s + i, m, sub, m) == 0) return true;
    }
    return false;
}

Affinity affinity_of_type(const char *t) {
    if (contains_ci(t, "INT")) return AFF_INTEGER;
    if (contains_ci(t, "CHAR") || contains_ci(t, "CLOB") || contains_ci(t, "TEXT")) return AFF_TEXT;
    if (contains_ci(t, "BLOB") || !*t) return AFF_NONE;
    if (contains_ci(t, "REAL") || contains_ci(t, "FLOA") || contains_ci(t, "DOUB")) return AFF_REAL;
    return AFF_NUMERIC;
}

/* A real with no fractional part that fits in int64 becomes an integer. */
/* Column affinity (SQLite's sqlite3VdbeIntegerAffinity): an integral real
 * strictly between the smallest and largest integer becomes an integer
 * (-9223372036854775808.0 stays a real). */
static Value real_to_int_if_exact(Value v) {
    double r = v.u.r;
    if (r > -9223372036854775808.0 && r < 9223372036854775808.0 && floor(r) == r) {
        int64_t i = (int64_t)r;
        if ((double)i == r) return v_int(i);
    }
    return v;
}

/* CAST(text AS NUMERIC) (sqlite3VdbeMemNumerify): an integer literal
 * that fits stays an integer (text_to_number gave one); a real becomes an
 * integer only when integral and within ±2^51 (sqlite3RealSameAsInt). */
static Value numerify_real(Value v) {
    double r = v.u.r;
    if (r >= -2251799813685248.0 && r < 2251799813685248.0 && floor(r) == r) return v_int((int64_t)r);
    return v;
}

Value apply_affinity(Arena *a, Value v, Affinity aff) {
    switch (aff) {
    case AFF_NONE: return v;
    case AFF_TEXT:
        if (v.type == VT_INT || v.type == VT_REAL) return value_to_text(a, v);
        return v;
    case AFF_NUMERIC:
    case AFF_INTEGER:
    case AFF_REAL: {
        if (v.type == VT_TEXT) {
            bool whole = false;
            Value n = text_to_number(v.u.s, v.n, &whole);
            if (!whole) return v;
            v = n;
        }
        if (v.type == VT_REAL && aff != AFF_REAL) return real_to_int_if_exact(v);
        if (v.type == VT_INT && aff == AFF_REAL) return v_real((double)v.u.i);
        return v;
    }
    }
    return v;
}

Value value_cast(Arena *a, Value v, Affinity aff) {
    if (v.type == VT_NULL) return v;
    switch (aff) {
    case AFF_INTEGER:
        if (v.type == VT_TEXT || v.type == VT_BLOB) return v_int(value_text_int(v.u.s, v.n));
        return v_int(value_as_int(v));
    case AFF_REAL:
        return v_real(value_as_real(v));
    case AFF_NUMERIC: {
        /* SQLite: casting a REAL or INTEGER to NUMERIC is a no-op (4.0 stays
         * 4.0); only text and blobs become integers when exact */
        if (v.type == VT_INT || v.type == VT_REAL) return v;
        Value n = value_to_numeric(v);
        if (n.type == VT_REAL) return numerify_real(n);
        return n;
    }
    case AFF_TEXT:
        return value_to_text(a, v);
    case AFF_NONE: {
        Value t = value_to_text(a, v);
        return v_blob(t.u.s, t.n);
    }
    }
    return v;
}

bool table_set_strict(Table *t, DbError *err) {
    t->strict = true;
    for (int i = 0; i < t->ncols; i++) {
        Column *c = &t->cols[i];
        const char *ty = c->decl_type ? c->decl_type : "";
        size_t n = strlen(ty);
        static const struct { const char *name; char code; } kinds[] = {
            {"INT", 'i'}, {"INTEGER", 'i'}, {"REAL", 'r'}, {"TEXT", 't'}, {"BLOB", 'b'}, {"ANY", 'a'}};
        c->strict = 0;
        for (size_t k = 0; k < sizeof kinds / sizeof kinds[0] && !c->strict; k++) {
            if (n == strlen(kinds[k].name) && ascii_casecmp_n(ty, n, kinds[k].name, n) == 0) c->strict = kinds[k].code;
        }
        if (!c->strict) {
            if (err && !n) return db_error(err, "syntax_error", ERR_AT_STATEMENT, "missing datatype for %s.%s", t->name, c->name);
            if (err) {
                db_error(err, "syntax_error", ERR_AT_STATEMENT, "unknown datatype for %s.%s: \"%s\"", t->name, c->name, ty);
                db_error_hint(err, "a STRICT table takes INT, INTEGER, REAL, TEXT, BLOB or ANY");
                return false;
            }
            c->strict = 'a';
        }
        if (c->strict == 'a') c->aff = AFF_NONE; /* (ANY keeps every value as it is) */
    }
    return true;
}
