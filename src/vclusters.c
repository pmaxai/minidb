/* Automatic clusters: see exec_int.h. */
#include "cacheset.h"
#include "colcache.h"
#include "exec_int.h"
#include "fts_index.h"
#include "ivf.h"
#include "methods.h"
#include "vcache.h"

#include <stdlib.h>
#include <string.h>

#ifndef CLUSTER_ROWS
#define CLUSTER_ROWS 16384
#endif
enum { MIN_ROWS = CLUSTER_ROWS }; /* fewer are scanned in no time */

/* Their place in the cache set, among those of indexes. */
static uint64_t place(int col) { return UINT64_MAX - (uint64_t)col; }

bool vector_scan_codes(void) {
    const char *m = default_method("vector_scan");
    return strcmp(m, "clusters") == 0 || strcmp(m, "sq8") == 0;
}

static bool on(void) { return strcmp(default_method("vector_scan"), "clusters") == 0; }

/* MINIDB_CLUSTERS_PREPARED=0: a bulk load makes the lists only; what
 * searches below recall 1 need of them is measured by CREATE VECTOR INDEX. */
static bool prepared(void) {
    static _Thread_local int p = -1;
    if (p < 0) {
        const char *e = getenv("MINIDB_CLUSTERS_PREPARED");
        p = !(e && strcmp(e, "0") == 0);
    }
    return p;
}

/* Lists made by k-means over some rows fit until the table is four times
 * as large. Rows are placed when a 32nd of all waits for that, so that
 * no search has to place many. */
void ivf_grow(CacheSet *cs, struct Ivf **slot, const Table *t, int col, bool l2, bool codes) {
    const size_t n = t->rows.len;
    if (*slot && n >= MIN_ROWS && ivf_made_rows(*slot) * 4 <= n) {
        ivf_free(*slot);
        *slot = ivf_build(t, col, l2, 0, codes);
        if (*slot) ivf_in_set(*slot, cs);
    } else if (*slot && ivf_rows(*slot) + n / 8 < n) {
        ivf_sync(*slot, t, col);
    }
}

void vclusters_grow(Db *db, Table *t, int col) {
    if (t->rows.len < MIN_ROWS || t->partial || t->origin || t->unsorted) return;
    CacheSet *cs = cache_use(t);
    if (!cs) return;
    cache_build_lock(cs);
    const char *name, *method;
    const bool indexed = vindex_grow(db, cs, t, col) ||
                         (vindex_find(db, t, col, false, &name, &method) && strncmp(method, "ivf", 3) == 0);
    struct Ivf **slot = cache_ivf(cs, place(col));
    const VCache *vc;
    struct Ivf *const was = *slot;
    if (*slot) {
        ivf_grow(cs, slot, t, col, false, true);
    } else if (on() && !indexed && (vc = vcache_get(t, col, false)) != NULL && vcache_none(vc) * 2 < t->rows.len) {
        *slot = ivf_build(t, col, false, 0, true);
        if (*slot) ivf_in_set(*slot, cs);
    }
    /* (new lists: what an index of the default method measures when it takes
     * them over is measured with them; it finds that made, or makes it again
     * if the table has changed much meanwhile) */
    if (*slot && *slot != was && !indexed && prepared()) vindex_measure(t, col, *slot);
    cache_build_unlock(cs);
}

void vclusters_make(Table *t, int col) {
    if (!on() || t->partial || t->origin || t->unsorted) return;
    CacheSet *cs = cache_use(t);
    if (!cs) return;
    cache_build_lock(cs);
    struct Ivf **slot = cache_ivf(cs, place(col));
    if (!*slot) {
        const VCache *vc = vcache_get(t, col, false);
        if (vc && vcache_none(vc) * 2 < t->rows.len) *slot = ivf_build(t, col, false, 0, false);
        if (*slot) ivf_in_set(*slot, cs);
    }
    cache_build_unlock(cs);
}

/* A bulk load (16384+ rows, or an eighth of a table that big) also codes
 * the int8 copy of its vector columns (cosine) right away, as part of
 * storing the vectors: exact searches then start from it instead of the
 * first one coding every row (vcache.h). And large tables get their
 * vectors clustered, and copies of their number columns (colcache.h),
 * which filtered searches test. */
void vectors_loaded(Db *db) {
    Table *t = catalog_find(&db->catalog, db->loaded);
    const size_t n = t ? t->rows.len : 0, added = db->loaded_rows;
    free(db->behind);
    db->behind = db->loaded;
    db->loaded = NULL;
    if (db->over && db->over(db->over_ud)) return; /* (nobody will search) */
    if (t && t->fts) {
        fts_pairs_loaded(t, added);
        cache_end();
        return;
    }
    const bool bulk = n >= MIN_ROWS && (added >= MIN_ROWS || added * 8 >= n);
    bool vectors = false;
    for (int c = 0; n && c < t->ncols; c++) {
        if (t->cols[c].vec_dims <= 0) continue;
        if (bulk && vector_scan_codes() && !t->partial && !t->origin) vcache_get(t, c, false);
        vclusters_grow(db, t, c);
        vectors = true;
    }
    if (vectors && bulk && !t->partial && !t->origin) colcache_loaded(t); /* (searches filter by them) */
    cache_end();
}

void vectors_idle(Db *db) {
    Table *t = db->behind ? catalog_find(&db->catalog, db->behind) : NULL;
    free(db->behind);
    db->behind = NULL;
    if (!t || t->rows.len < MIN_ROWS || t->partial || t->origin) return;
    CacheSet *cs = cache_peek(t);
    for (int c = 0; cs && c < t->ncols; c++) {
        if (t->cols[c].vec_dims <= 0) continue;
        cache_build_lock(cs);
        vindex_sync(db, cs, t, c);
        struct Ivf *ix = *cache_ivf(cs, place(c));
        if (ix) ivf_sync(ix, t, c);
        cache_build_unlock(cs);
    }
    cache_end();
}

bool vclusters_there(const Table *t, int col, bool l2) {
    CacheSet *cs = l2 || !on() || t->rows.len < MIN_ROWS / 2 ? NULL : cache_peek(t);
    if (!cs) return false;
    cache_build_lock(cs);
    bool there = *cache_ivf(cs, place(col)) != NULL;
    cache_build_unlock(cs);
    return there;
}

struct Ivf *vclusters_get(const Table *t, int col, bool l2) {
    CacheSet *cs = l2 || !on() ? NULL : cache_peek(t);
    if (!cs) return NULL;
    cache_build_lock(cs);
    struct Ivf *ix = *cache_ivf(cs, place(col));
    if (ix) ivf_sync(ix, t, col);
    cache_build_unlock(cs);
    return ix;
}

struct Ivf *vclusters_take(CacheSet *cs, int col, bool l2) {
    if (l2 || !on()) return NULL;
    struct Ivf **slot = cache_ivf(cs, place(col)), *ix = *slot;
    *slot = NULL;
    return ix;
}

void vclusters_give(CacheSet *cs, int col, bool l2, struct Ivf *ix) {
    struct Ivf **slot = l2 || !on() ? NULL : cache_ivf(cs, place(col));
    if (slot && ix && !*slot) *slot = ix;
    else ivf_free(ix);
}
