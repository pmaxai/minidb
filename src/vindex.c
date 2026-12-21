/* Vector indexes: see exec_int.h. */
#include "fts.h"
#include "codec.h"
#include "exec_int.h"
#include "store.h"

#include "cacheset.h"
#include "ivf.h"
#include "pragma.h"
#include "vcache.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* A vector index. Method "flat" keeps no data (searches are exact scans);
 * "ivf" has an inverted file (ivf.h) in the table's cache set, built at
 * CREATE or on first use. */
typedef struct VecIndex {
    char *name;
    char *table;
    int col;
    bool l2;            /* metric: l2 (true) or cosine (false) */
    const char *method; /* static name from the method registry */
    uint64_t seq;       /* creation order (catalog_next_seq); names its data in
                           the cache set */
} VecIndex;

static void vindex_free(VecIndex *vi) {
    free(vi->name);
    free(vi->table);
    free(vi);
}

/* The data of a dropped index goes too, unless other threads use it. */
static void forget_data(Db *db, const VecIndex *vi) {
    Table *t = catalog_find(&db->catalog, vi->table);
    CacheSet *cs = t && !db->in_txn ? cache_peek(t) : NULL;
    if (!cs || cs->holders != 1) return;
    cache_build_lock(cs);
    Ivf **slot = cache_ivf(cs, vi->seq);
    ivf_free(*slot);
    *slot = NULL;
    cache_build_unlock(cs);
}

/* A copy of every vector index of src into dst (small objects). */
void vindex_map_copy(HashMap *dst, const HashMap *src) {
    hm_init(dst, true);
    size_t it = 0;
    const HmEntry *he;
    while (hm_next(src, &it, &he)) {
        const VecIndex *vi = he->value;
        VecIndex *c = xcalloc(1, sizeof(VecIndex));
        *c = *vi;
        c->name = xstrndup(vi->name, strlen(vi->name));
        c->table = xstrndup(vi->table, strlen(vi->table));
        hm_put(dst, c->name, strlen(c->name), c);
    }
}

void vindex_map_free(HashMap *m) {
    size_t it = 0;
    const HmEntry *he;
    while (hm_next(m, &it, &he)) vindex_free(he->value);
    hm_free(m);
}

/* BEGIN: keep a copy of every vector index for ROLLBACK. */
void vindex_txn_begin(Db *db) {
    vindex_map_copy(&db->snap_vindexes, &db->vindexes);
}

void vindex_restore(Db *db, const HashMap *snap) {
    HashMap back;
    vindex_map_copy(&back, snap);
    vindex_free_all(db);
    db->vindexes = back;
}

/* COMMIT drops the copies; ROLLBACK puts them back. */
void vindex_txn_end(Db *db, bool commit) {
    if (!commit) {
        vindex_free_all(db);
        db->vindexes = db->snap_vindexes;
        return;
    }
    size_t it = 0;
    const HmEntry *he;
    while (hm_next(&db->snap_vindexes, &it, &he)) vindex_free(he->value);
    hm_free(&db->snap_vindexes);
}

void vindex_free_all(Db *db) {
    vindex_map_free(&db->vindexes);
}

/* vi's inverted file over t, built or brought up to date now. The int8
 * copy first (IVF-SQ8): list walks skip rows by its bounds, read from
 * per-list copies of the codes that the build makes when the copy exists;
 * queries far from every cluster scan it (vcache.h). NULL if t has no
 * usable vectors, or the cache set is not to be had. */
static Ivf *index_data(const VecIndex *vi, const Table *t) {
    CacheSet *cs = cache_use(t);
    if (!cs) return NULL;
    cache_build_lock(cs);
    Ivf **slot = cache_ivf(cs, vi->seq);
    if (!*slot) {
        if (t->rows.len >= 16384) vcache_get((Table *)t, vi->col, vi->l2);
        *slot = ivf_build(t, vi->col, vi->l2, 0);
        if (*slot) ivf_in_set(*slot, cs);
    } else {
        ivf_sync(*slot, t, vi->col);
    }
    Ivf *ix = *slot;
    cache_build_unlock(cs);
    return ix;
}

/* The lists a search may read (ivf_nprobe; calibrates when due). */
static int probes_for(const VecIndex *vi, Ivf *ix, const Table *t, size_t k, double sel) {
    if (strcmp(vi->method, "ivf_probe") != 0) return 0;
    CacheSet *cs = cache_use(t);
    if (!cs) return 0;
    cache_build_lock(cs);
    int n = ivf_nprobe(ix, t, vi->col, vector_recall(), k, sel);
    cache_build_unlock(cs);
    return n;
}

bool exec_create_vector_index(Db *db, VecIndexDef *d, Output *out, DbError *err) {
    if (index_name_used(db, d->name)) {
        return db_error(err, "index_exists", d->name_off, "index %s already exists", d->name);
    }
    Table *t = db_table(db, d->table);
    if (!t) {
        db_error(err, "no_such_table", d->table_off, "no such table: %s", d->table);
        table_list_hint(db, err, d->table);
        return false;
    }
    if (t->fts) return fts_refuse(t, "indexed", d->table_off, err);
    int col = table_find_column(t, d->column);
    if (col < 0) {
        db_error(err, "no_such_column", d->column_off, "no such column: %s", d->column);
        column_list_hint(err, t, d->column);
        return false;
    }
    if (t->cols[col].vec_dims <= 0) {
        db_error(err, "syntax_error", d->column_off, "column %s is not a VECTOR column", d->column);
        db_error_hint(err, "vector indexes need a column declared as VECTOR(n)");
        return false;
    }
    bool l2 = ascii_casecmp_n(d->metric, strlen(d->metric), "l2", 2) == 0;
    bool cos = ascii_casecmp_n(d->metric, strlen(d->metric), "cosine", 6) == 0;
    if (!l2 && !cos) {
        db_error(err, "syntax_error", d->metric_off, "unknown metric: %s", d->metric);
        db_error_hint(err, "expected METRIC cosine or METRIC l2");
        return false;
    }
    const char *want = d->method ? d->method : default_method("vector_index");
    const char *method = method_find("vector_index", want);
    if (!method) {
        db_error(err, "no_such_method", d->method ? d->method_off : d->name_off,
                 "no such vector_index method: %s", want);
        db_error_hint(err, "methods for vector_index: flat, ivf, ivf_probe");
        return false;
    }
    VecIndex *vi = xcalloc(1, sizeof(VecIndex));
    vi->seq = catalog_next_seq();
    vi->name = xstrndup(d->name, strlen(d->name));
    vi->table = xstrndup(t->name, strlen(t->name));
    vi->col = col;
    vi->l2 = l2;
    vi->method = method;
    if (strncmp(method, "ivf", 3) == 0) { /* ivf, ivf_probe */
        Ivf *ix = index_data(vi, t);
        if (ix) probes_for(vi, ix, t, 10, 1);
    }
    hm_put(&db->vindexes, d->name, strlen(d->name), vi);
    out_changes(out, 0);
    return true;
}

bool vindex_topk(Db *db, const Table *t, int col, bool l2, const float *q, uint32_t dims, size_t k, IvfKeep keep,
                 void *ud, double sel, Arena *a, uint32_t **pos, size_t *n, const char **name, const char **method,
                 IvfStats *st) {
    size_t it = 0;
    const HmEntry *he;
    while (hm_next(&db->vindexes, &it, &he)) {
        VecIndex *vi = he->value;
        if (vi->col != col || vi->l2 != l2 || strncmp(vi->method, "ivf", 3) != 0 ||
            ascii_casecmp_n(vi->table, strlen(vi->table), t->name, strlen(t->name)) != 0) {
            continue;
        }
        Ivf *ix = index_data(vi, t); /* (after opening a file: built on first use) */
        if (!ix) return false;
        *name = vi->name;
        *method = vi->method;
        /* the column's int8 copy, if scans built one (none is built here) */
        VCache *vc = vcache_peek((Table *)t, col, l2);
        VcQuery vq;
        bool have = vc && vcache_query(vc, q, dims, &vq);
        int nprobe = probes_for(vi, ix, t, k, sel);
        bool ok = ivf_search(ix, t, col, q, dims, k, keep, ud, a, pos, n, st, have ? &vq : NULL, nprobe);
        if (have) vcache_query_free(&vq);
        return ok;
    }
    return false;
}

/* "did you mean …? indexes: …" over named, unique and vector indexes. */
static void index_list_hint(Db *db, DbError *err, const char *want) {
    NameHint h;
    name_hint_init(&h, want);
    size_t it = 0;
    const HmEntry *e;
    while (hm_next(&db->catalog.tables, &it, &e)) {
        const Table *t = e->value;
        for (size_t k = 0; k < t->keys.len; k++) {
            if (t->keys.items[k].name) name_hint_add(&h, t->keys.items[k].name);
        }
        for (size_t k = 0; k < t->indexes.len; k++) name_hint_add(&h, t->indexes.items[k].name);
    }
    it = 0;
    while (hm_next(&db->vindexes, &it, &e)) name_hint_add(&h, ((const VecIndex *)e->value)->name);
    name_hint_set(&h, err, "indexes");
}

bool exec_drop_index(Db *db, DropIndex *d, Output *out, DbError *err) {
    void *v = NULL;
    if (!hm_remove(&db->vindexes, d->name, strlen(d->name), &v)) {
        if (drop_plain_index(db, d->name)) {
            out_changes(out, 0);
            return true;
        }
        if (d->if_exists) {
            out_changes(out, 0);
            return true;
        }
        db_error(err, "no_such_index", d->name_off, "no such index: %s", d->name);
        index_list_hint(db, err, d->name);
        return false;
    }
    forget_data(db, v);
    vindex_free(v);
    out_changes(out, 0);
    return true;
}

/* ALTER TABLE … RENAME TO: the vector indexes follow their table. */
void vindex_rename_table(Db *db, const char *old_name, const char *new_name) {
    size_t it = 0;
    const HmEntry *he;
    while (hm_next(&db->vindexes, &it, &he)) {
        VecIndex *vi = he->value;
        if (ascii_casecmp_n(vi->table, strlen(vi->table), old_name, strlen(old_name)) == 0) {
            free(vi->table);
            vi->table = xstrndup(new_name, strlen(new_name));
        }
    }
}

/* Drops the vector indexes of a table that is being dropped. */
void drop_table_indexes(Db *db, const char *table) {
    for (;;) {
        size_t it = 0;
        const HmEntry *he;
        VecIndex *hit = NULL;
        while (hm_next(&db->vindexes, &it, &he)) {
            VecIndex *vi = he->value;
            if (ascii_casecmp_n(vi->table, strlen(vi->table), table, strlen(table)) == 0) hit = vi;
        }
        if (!hit) return;
        hm_remove(&db->vindexes, hit->name, strlen(hit->name), NULL);
        vindex_free(hit);
    }
}

/* ---- file image (store.c): the vector index definitions ---- */
static int by_seq(const void *a, const void *b) {
    const VecIndex *x = *(VecIndex *const *)a, *y = *(VecIndex *const *)b;
    return (x->seq > y->seq) - (x->seq < y->seq);
}

void vindex_encode(Db *db, StrBuf *sb) {
    VecIndex **v = xmalloc(sizeof(VecIndex *) * (db->vindexes.len + 1));
    size_t it = 0, n = 0;
    const HmEntry *he;
    while (hm_next(&db->vindexes, &it, &he)) v[n++] = he->value;
    if (n > 1) qsort(v, n, sizeof *v, by_seq);
    enc_u32(sb, (uint32_t)n);
    for (size_t i = 0; i < n; i++) {
        enc_str(sb, v[i]->name);
        enc_str(sb, v[i]->table);
        enc_u32(sb, (uint32_t)v[i]->col);
        enc_u8(sb, v[i]->l2);
        enc_str(sb, v[i]->method);
        enc_i64(sb, (int64_t)v[i]->seq);
    }
    free(v);
}

bool vindex_decode(Db *db, Dec *d, Arena *a) {
    HashMap fresh;
    hm_init(&fresh, true);
    uint32_t n = dec_u32(d);
    for (uint32_t i = 0; i < n && d->ok; i++) {
        char *name = dec_str(d, a), *table = dec_str(d, a);
        uint32_t col = dec_u32(d);
        bool l2 = dec_u8(d) != 0;
        char *mname = dec_str(d, a);
        uint64_t seq = (uint64_t)dec_i64(d);
        const char *method = mname ? method_find("vector_index", mname) : NULL;
        if (!d->ok || !name || !table) {
            d->ok = false;
            break;
        }
        if (!method) method = default_method("vector_index");
        VecIndex *vi = xcalloc(1, sizeof(VecIndex));
        vi->seq = seq;
        catalog_seen_seq(seq);
        vi->name = xstrndup(name, strlen(name));
        vi->table = xstrndup(table, strlen(table));
        vi->col = (int)col;
        vi->l2 = l2;
        vi->method = method;
        void *old = hm_put(&fresh, vi->name, strlen(vi->name), vi);
        if (old) vindex_free(old);
    }
    vindex_map_free(&db->vindexes);
    db->vindexes = fresh;
    return d->ok;
}

/* DROP COLUMN (alter_col.c): the index on column col of table, if any. */
const char *vindex_on_column(Db *db, const char *table, int col) {
    size_t it = 0;
    const HmEntry *he;
    while (hm_next(&db->vindexes, &it, &he)) {
        const VecIndex *vi = he->value;
        if (vi->col == col && ascii_casecmp_n(vi->table, strlen(vi->table), table, strlen(table)) == 0) return vi->name;
    }
    return NULL;
}

/* After column col of table was dropped: later columns move down one. */
void vindex_shift_column(Db *db, const char *table, int col) {
    size_t it = 0;
    const HmEntry *he;
    while (hm_next(&db->vindexes, &it, &he)) {
        VecIndex *vi = he->value;
        if (vi->col > col && ascii_casecmp_n(vi->table, strlen(vi->table), table, strlen(table)) == 0) vi->col--;
    }
}

bool vindex_find(Db *db, const Table *t, int col, bool l2, const char **name, const char **method) {
    size_t it = 0;
    const HmEntry *he;
    while (hm_next(&db->vindexes, &it, &he)) {
        const VecIndex *vi = he->value;
        if (vi->col == col && vi->l2 == l2 &&
            ascii_casecmp_n(vi->table, strlen(vi->table), t->name, strlen(t->name)) == 0) {
            *name = vi->name;
            *method = vi->method;
            return true;
        }
    }
    return false;
}

size_t vindex_list(Db *db, const char *table, VecIndexInfo *out, size_t max) {
    size_t it = 0, n = 0;
    const HmEntry *he;
    while (hm_next(&db->vindexes, &it, &he)) {
        const VecIndex *vi = he->value;
        if (table && ascii_casecmp_n(vi->table, strlen(vi->table), table, strlen(table)) != 0) continue;
        if (n < max) out[n] = (VecIndexInfo){vi->name, vi->table, vi->col, vi->l2 ? "l2" : "cosine", vi->method, vi->seq};
        n++;
    }
    return n;
}
