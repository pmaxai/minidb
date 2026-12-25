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

/* Lists made by k-means over some rows fit until the table is four times
 * as large. Rows are placed when an eighth of all waits for that (or no
 * input comes: vectors_idle), so that no search has to place many. */
void ivf_grow(CacheSet *cs, struct Ivf **slot, const Table *t, int col, bool l2, bool codes) {
    const size_t n = t->rows.len;
    if (*slot && n >= MIN_ROWS && ivf_made_rows(*slot) * 4 <= n) {
        struct Ivf *new = ivf_build(t, col, l2, 0, codes);
        cache_retire(cs, *slot);
        *slot = new;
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
    if (*slot) {
        ivf_grow(cs, slot, t, col, false, true);
    } else if (on() && !indexed && (vc = vcache_get(t, col, false)) != NULL && vcache_none(vc) * 2 < t->rows.len) {
        *slot = ivf_build(t, col, false, 0, true);
        if (*slot) ivf_in_set(*slot, cs);
    }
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
    const bool again = db->behind && strcmp(db->behind, db->loaded) == 0;
    const bool bulk = n >= MIN_ROWS && (added >= MIN_ROWS || added * 8 >= n);
    db->behind_bulk = bulk || (again && db->behind_bulk);
    free(db->behind);
    db->behind = db->loaded;
    db->loaded = NULL;
    const InputLeft left = db->left ? db->left(db->left_ud) : INPUT_OPEN;
    if (left == INPUT_OVER) return; /* (nobody will search) */
    if (t && t->fts) {
        if (left == INPUT_COMING) return; /* (maybe the load goes on: then more words come) */
        fts_pairs_loaded(t, added);
        cache_end();
        return;
    }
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

void vectors_idle(Db *db, bool (*stop)(void *), void *ud) {
    char *behind = db->behind;
    Table *t = behind ? catalog_find(&db->catalog, behind) : NULL;
    db->behind = NULL;
    if (!t || t->rows.len < MIN_ROWS || t->partial || t->origin) {
        free(behind);
        db->behind_bulk = false;
        return;
    }
    CacheSet *cs = cache_peek(t);
    for (int c = 0; cs && c < t->ncols; c++) {
        if (t->cols[c].vec_dims <= 0) continue;
        cache_build_lock(cs);
        vindex_sync(db, cs, t, c);
        struct Ivf *ix = *cache_ivf(cs, place(c));
        if (ix) ivf_sync(ix, t, c);
        /* (lists of a bulk load that no index has taken yet: what an index
         * of the default method would measure first, while nobody waits) */
        const char *name, *method;
        const bool measure = ix && db->behind_bulk && vindex_numbers_idle() && !db->hub && !db->in_txn &&
                             !vindex_find(db, t, c, false, &name, &method);
        const bool went_on = !measure || (!(stop && stop(ud)) && vindex_measure(t, c, ix, stop, ud));
        cache_build_unlock(cs);
        if (!went_on) { /* (input came: again when there is time) */
            db->behind = behind;
            behind = NULL;
            break;
        }
    }
    if (behind) db->behind_bulk = false;
    free(behind);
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
    else cache_retire(cs, ix);
}
