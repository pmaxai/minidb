/* Vector indexes: see exec_int.h. */
#include "fts.h"
#include "codec.h"
#include "colcache.h"
#include "colindex_int.h"
#include "exec_int.h"
#include "fts_index.h"
#include "store.h"

#include "cacheset.h"
#include "catrec.h"
#include "ivf.h"
#include "ivf_file.h"
#include "pragma.h"
#include "vcache.h"

#include <math.h>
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
    bool temp;          /* of a TEMP table: the session's own, as the table */
} VecIndex;

/* Methods whose lists carry the short codes (ivf_est and ivf_rank read them). */
static bool has_codes(const char *method) { return strcmp(method, "ivf_est") == 0 || strcmp(method, "ivf_rank") == 0; }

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
    vclusters_give(cs, vi->col, vi->l2, *slot);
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

static void *index_copy(void *v, void *ud) {
    (void)ud;
    const VecIndex *vi = v;
    VecIndex *c = xcalloc(1, sizeof(VecIndex));
    *c = *vi;
    c->name = xstrndup(vi->name, strlen(vi->name));
    c->table = xstrndup(vi->table, strlen(vi->table));
    return c;
}

/* The indexes of TEMP tables stay out of what sessions share. */
void vindex_map_copy_stored(HashMap *dst, const HashMap *src) {
    hm_init(dst, true);
    size_t it = 0;
    const HmEntry *he;
    while (hm_next(src, &it, &he)) {
        const VecIndex *vi = he->value;
        if (!vi->temp) hm_put(dst, vi->name, strlen(vi->name), index_copy(he->value, NULL));
    }
}

void vindex_temps_move(HashMap *from, HashMap *to, Catalog *cat) {
    HashMap rest;
    hm_init(&rest, true);
    size_t it = 0;
    const HmEntry *he;
    while (hm_next(from, &it, &he)) {
        VecIndex *vi = he->value;
        const Table *t = vi->temp ? catalog_find(cat, vi->table) : NULL;
        const bool stays = t && t->temp && !hm_get(to, vi->name, strlen(vi->name), NULL);
        if (vi->temp && !stays) vindex_free(vi);
        else hm_put(stays ? to : &rest, vi->name, strlen(vi->name), vi);
    }
    hm_free(from);
    *from = rest;
}

/* The same, walked in src's order (a search takes the first index that
 * fits): for a second session that must answer as the first would. */
void vindex_map_copy_same(HashMap *dst, const HashMap *src) { hm_copy(dst, src, index_copy, NULL); }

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

/* ---- data in the file ---- */

typedef VEC(int64_t) RowidVec;

static bool note_rowid(void *ud, int64_t rowid, const uint8_t *data, uint32_t len) {
    (void)data, (void)len;
    RowidVec *v = ud;
    vec_push(v, rowid);
    return true;
}

static int cmp_rowid(const void *a, const void *b) {
    int64_t x = *(const int64_t *)a, y = *(const int64_t *)b;
    return (x > y) - (x < y);
}

/* The index made from the one in the file (rows changed since are placed
 * anew), NULL if there is none or too much has changed. */
static Ivf *stored_data(Db *db, const VecIndex *vi, const Table *t) {
    const DirEntry *e = store_index(db, t, vi->seq);
    if (!e || t->unsorted || !store_pin_view(db)) return NULL;
    size_t max = t->rows.len / 2 + 1000;
    RowidVec changed = {0};
    table_tree_lock();
    /* (changes not in the file yet) */
    bool ok = t->tree && t->tree->flushed >= t->log_all && t->log.len <= max && t->tree->root == t->root;
    for (size_t i = 0; ok && i < t->log.len; i++) vec_push(&changed, t->log.items[i]);
    table_tree_unlock();
    ok = ok && store_changed_rows(db, t, e->src_gen, max, note_rowid, &changed);
    Ivf *ix = NULL;
    if (ok) {
        if (changed.len > 1) qsort(changed.items, changed.len, sizeof(int64_t), cmp_rowid);
        IvfFile *f = ivf_file_open(db->pager, e->root, (uint64_t)e->last_rowid);
        if (f) ix = ivf_file_load(f, db->pager, t, vi->col, changed.items, changed.len,
                                   has_codes(vi->method));
        ivf_file_free(f);
    }
    vec_free(&changed);
    return ix;
}

void vindex_each(const HashMap *vindexes, void (*fn)(void *ud, const char *table, uint64_t seq), void *ud) {
    size_t it = 0;
    const HmEntry *he;
    while (hm_next(vindexes, &it, &he)) {
        const VecIndex *vi = he->value;
        if (strncmp(vi->method, "ivf", 3) == 0) fn(ud, vi->table, vi->seq);
    }
}

bool vindex_encode_data(const Table *t, uint64_t seq, struct BlobOut *o) {
    CacheSet *cs = cacheset_share((Table *)t);
    bool ok = false;
    if (cs && cache_build_trylock(cs)) {
        const Ivf *ix = *cache_ivf(cs, seq);
        ok = ix && ivf_in_sync(ix, t) && ivf_encode(ix, o);
        cache_build_unlock(cs);
    }
    cacheset_release(cs);
    return ok;
}

bool vindex_for_topk(Scan *sc, const Table *t, int *col, bool *l2, const Expr **q, uint64_t *seq,
                     const DirEntry **stored, const char **name, const char **method) {
    int metric;
    if (!sc->topk_e || !vec_distance_term(sc->topk_e, &sc->sl->src[0], &metric, col, q)) return false;
    *l2 = metric == 1;
    const Db *db = sc->ctx->db;
    size_t it = 0;
    const HmEntry *he;
    while (hm_next(&db->vindexes, &it, &he)) {
        const VecIndex *vi = he->value;
        if (vi->col != *col || vi->l2 != *l2 || strncmp(vi->method, "ivf", 3) != 0 ||
            ascii_casecmp_n(vi->table, strlen(vi->table), t->name, strlen(t->name)) != 0) {
            continue;
        }
        *seq = vi->seq;
        *stored = store_index(db, t, vi->seq);
        *name = vi->name;
        *method = vi->method;
        return true;
    }
    return false;
}

/* vi's inverted file over t, built or brought up to date now. For a build
 * the int8 copy comes first (IVF-SQ8): walks of an exact search skip rows
 * by its bounds, read from per-list copies of the codes that the build
 * makes when the copy exists; queries far from every cluster scan it
 * (vcache.h). An index from the file is ready without it, which is most of
 * the time until the first search. NULL if t has no usable vectors, or the
 * cache set is not to be had. */
static Ivf *index_data(Db *db, const VecIndex *vi, const Table *t) {
    CacheSet *cs = cache_use(t);
    if (!cs) return NULL;
    cache_build_lock(cs);
    Ivf **slot = cache_ivf(cs, vi->seq);
    if (!*slot) {
        *slot = stored_data(db, vi, t);
        if (!*slot && t->rows.len >= 16384) vcache_get((Table *)t, vi->col, vi->l2);
        if (!*slot && (*slot = vclusters_take(cs, vi->col, vi->l2))) {
            ivf_ahead_settle(*slot, t, strcmp(vi->method, "ivf_rank") == 0);
        }
        if (*slot && !ivf_in_sync(*slot, t)) ivf_sync(*slot, t, vi->col);
        if (!*slot) {
            *slot = ivf_build(t, vi->col, vi->l2, 0, has_codes(vi->method));
            if (*slot && t->uid && t->rows.len >= STORED_INDEX_ROWS) db->index_built = true;
        }
        if (*slot) ivf_in_set(*slot, cs);
    } else {
        ivf_sync(*slot, t, vi->col);
    }
    Ivf *ix = *slot;
    cache_build_unlock(cs);
    return ix;
}

/* The next vector index of method ivf… on t.col after *it. */
static const VecIndex *next_on(const Db *db, const Table *t, int col, size_t *it) {
    const HmEntry *he;
    while (hm_next(&db->vindexes, it, &he)) {
        const VecIndex *vi = he->value;
        if (vi->col == col && strncmp(vi->method, "ivf", 3) == 0 &&
            ascii_casecmp_n(vi->table, strlen(vi->table), t->name, strlen(t->name)) == 0) {
            return vi;
        }
    }
    return NULL;
}

bool vindex_grow(Db *db, CacheSet *cs, const Table *t, int col) {
    bool any = false;
    size_t it = 0;
    for (const VecIndex *vi; (vi = next_on(db, t, col, &it));) {
        Ivf **slot = cache_ivf(cs, vi->seq);
        any |= *slot != NULL;
        ivf_grow(cs, slot, t, col, vi->l2, has_codes(vi->method));
    }
    return any;
}

void vindex_sync(Db *db, CacheSet *cs, const Table *t, int col) {
    size_t it = 0;
    for (const VecIndex *vi; (vi = next_on(db, t, col, &it));) {
        Ivf *ix = *cache_ivf(cs, vi->seq);
        if (ix) ivf_sync(ix, t, col);
    }
}

/* (ivf_int.h) MINIDB_IVF_SCAN: 2 is ab, where every other search of a thread
 * scans the first codes by planes: the thread's next one does if the flag is set. */
extern _Thread_local bool ivf_scan_planes;
int ivf_scan_mode(void);

static double thread_ns(void);

/* ivf_rank: the rows of the best estimates that get an exact distance first. */
static int rank_rows(double target, size_t k) { return (int)(target >= 0.99 ? 5 * k + 20 : 3 * k + 10); }

/* MINIDB_IVF_FIRST=codes (for measurements): filtered searches below recall 1
 * go by the estimate and the short codes at once (IvfMode.first). */
static bool exact_first(void) {
    static int on = -1;
    int v = __atomic_load_n(&on, __ATOMIC_RELAXED);
    if (v < 0) {
        const char *env = getenv("MINIDB_IVF_FIRST");
        v = !(env && strcmp(env, "codes") == 0);
        __atomic_store_n(&on, v, __ATOMIC_RELAXED);
    }
    return v;
}

/* ivf_rank at CREATE VECTOR INDEX: the slacks of the usual targets for 10
 * rows are measured then, not by the first searches. */
static void rank_prepare(const VecIndex *vi, Ivf *ix, const Table *t) {
    CacheSet *cs = cache_use(t);
    if (!cs) return;
    cache_build_lock(cs);
    double T0 = thread_ns();
    ivf_est_ready(ix, vi->col);
    if (getenv("MINIDB_VTIME")) fprintf(stderr, "est_ready %.1f ms\n", (thread_ns() - T0) / 1e6);
    static const double targets[] = {0.95, 0.99};
    int ranks[2];
    double misses[2];
    for (int i = 0; i < 2; i++) ranks[i] = rank_rows(targets[i], 10), misses[i] = ivf_est_miss(targets[i]);
    T0 = thread_ns();
    ivf_rank_calibrate(ix, t, vi->col, 10, targets, ranks, misses, 2);
    if (getenv("MINIDB_VTIME")) fprintf(stderr, "calibrate %.1f ms\n", (thread_ns() - T0) / 1e6), T0 = thread_ns();
    const size_t deep = exact_first() ? ivf_first_depth(ix, t, vi->col) : 0;
    if (getenv("MINIDB_VTIME")) fprintf(stderr, "first_depth %zu: %.1f ms\n", deep, (thread_ns() - T0) / 1e6);
    if (ivf_scan_mode() == 2) { /* (MINIDB_IVF_SCAN=ab: each of the two scans gets the slack measured with it) */
        ivf_scan_planes = true;
        ivf_rank_calibrate(ix, t, vi->col, 10, targets, ranks, misses, 2);
        ivf_scan_planes = false;
    }
    cache_build_unlock(cs);
}

/* How exact a search for k rows, of which about sel pass its filter, has
 * to be (measures what the methods need for that when it is due). */
static IvfMode search_mode(const VecIndex *vi, Ivf *ix, const Table *t, size_t k, double sel, const ColTests *tests) {
    IvfMode m = {.share = sel, .tests = tests};
    double miss = 1 - vector_recall();
    bool est = has_codes(vi->method);
    if (miss <= 0 || (!est && strcmp(vi->method, "ivf_probe") != 0)) return m;
    CacheSet *cs = cache_use(t);
    if (!cs) return m;
    cache_build_lock(cs);
    if (est) {
        ivf_est_ready(ix, vi->col);
        m.miss = ivf_est_miss(vector_recall());
        /* ivf_rank: exact distances for so many of the best by the codes
         * (on the bench's data the 3-bit estimate puts 95% of the true
         * 10 nearest among its best 20, 99% among 40) */
        if (strcmp(vi->method, "ivf_rank") == 0) {
            m.rank = rank_rows(vector_recall(), k);
            /* (measured without filters: with one the bounds stay as they are) */
            if (!tests) m.slack = ivf_rank_slack(ix, t, vi->col, vector_recall(), k, m.rank, m.miss);
        }
        m.first = tests && tests->all && exact_first() && (double)k <= (double)ivf_first_depth(ix, t, vi->col) * sel;
    } else {
        m.nprobe = ivf_nprobe(ix, t, vi->col, vector_recall(), k, sel);
    }
    cache_build_unlock(cs);
    return m;
}

void indexes_prepare(Db *db, Table *t) {
    if (t->fts) fts_index_get(t, &db->stmt_arena);
    size_t it = 0;
    const HmEntry *he;
    while (hm_next(&db->vindexes, &it, &he)) {
        const VecIndex *vi = he->value;
        if (strncmp(vi->method, "ivf", 3) != 0 || ascii_casecmp_n(vi->table, strlen(vi->table), t->name, strlen(t->name)) != 0) continue;
        Ivf *ix = index_data(db, vi, t);
        if (ix) search_mode(vi, ix, t, 10, 1, NULL);
    }
}

bool vindex_numbers_idle(void) {
    static int on = -1;
    int v = __atomic_load_n(&on, __ATOMIC_RELAXED);
    if (v < 0) {
        v = strcmp(default_method("index_numbers"), "create") != 0;
        __atomic_store_n(&on, v, __ATOMIC_RELAXED);
    }
    return v;
}

bool vindex_measure(const Table *t, int col, Ivf *ix, bool (*stop)(void *), void *ud) {
    /* (only what CREATE VECTOR INDEX of ivf_rank measures whatever the
     * recall target is then: rank_prepare) */
    const char *method = method_find("vector_index", default_method("vector_index"));
    if (!method || strcmp(method, "ivf_rank") != 0 || !ivf_ahead_begin(ix, t)) return true;
    const VecIndex vi = {.col = col, .method = method};
    ivf_stop_set(stop, ud);
    rank_prepare(&vi, ix, t);
    const bool stopped = ivf_stop_asked();
    ivf_stop_set(NULL, NULL);
    return !stopped;
}

bool exec_create_vector_index(Db *db, VecIndexDef *d, Output *out, DbError *err) {
    if (!name_allowed(d->name, d->name_off, err)) return false;
    if (index_name_used(db, d->name)) {
        return db_error(err, "index_exists", d->name_off, "index %s already exists", d->name);
    }
    Table *t = db_table(db, d->table);
    if (!t) return no_table(db, 0, d->table, d->table_off, "indexed", err);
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
        db_error_hint(err, "methods for vector_index: flat, ivf, ivf_est, ivf_probe, ivf_rank");
        return false;
    }
    VecIndex *vi = xcalloc(1, sizeof(VecIndex));
    vi->seq = catalog_next_seq();
    vi->name = xstrndup(d->name, strlen(d->name));
    vi->table = xstrndup(t->name, strlen(t->name));
    vi->temp = t->temp;
    vi->col = col;
    vi->l2 = l2;
    vi->method = method;
    if (strncmp(method, "ivf", 3) == 0) { /* ivf, ivf_est, ivf_probe, ivf_rank */
        Ivf *ix = index_data(db, vi, t);
        if (ix) search_mode(vi, ix, t, 10, 1, NULL);
        if (ix && strcmp(method, "ivf_rank") == 0) rank_prepare(vi, ix, t);
    }
    hm_put(&db->vindexes, d->name, strlen(d->name), vi);
    out_changes(out, 0);
    return true;
}

/* MINIDB_VTIME=1 (for measuring methods): the thread CPU time of the index
 * searches per method, recall target and filter share, with the rows
 * refined and the exact distances, printed to stderr at exit. */
#include <pthread.h>
#include <time.h>
static pthread_mutex_t vtime_lock = PTHREAD_MUTEX_INITIALIZER;
typedef struct VTime {
    const char *method;
    double target, sel, ns;
    long n, refined, exact, groups, lists;
} VTime;
extern _Thread_local long ivf_walk_refined, ivf_walk_exact, ivf_tree_groups, ivf_tree_lists;
extern _Thread_local bool ivf_groups_skip, ivf_sample_lists;
int ivf_sample_mode(void); /* (ivf_int.h) */
int ivf_centred_mode(void);
extern _Thread_local bool ivf_centred_plain;
/* MINIDB_IVF_GROUPS=ab with MINIDB_VTIME: the searches of a thread in pairs,
 * one of each pair without the groups of ivf_groups.c and timed apart (the
 * same process and memory for both: between processes the same code
 * differs by a third). A script that sends every query twice in a row gets
 * each query both ways, the first of a pair in turn with and without. */
static bool groups_ab(void) {
    static int ab = -1;
    int on = __atomic_load_n(&ab, __ATOMIC_RELAXED);
    if (on < 0) {
        const char *env = getenv("MINIDB_IVF_GROUPS");
        on = env && strcmp(env, "ab") == 0;
        __atomic_store_n(&ab, on, __ATOMIC_RELAXED);
    }
    return on;
}
static VTime vtimes[32];
static int nvt;
static void vtime_dump(void) {
    for (int i = 0; i < nvt; i++) {
        fprintf(stderr, "vtime %s %.2f sel %.3f: %ld searches, %.1f us each, refined %.0f, exact %.0f", vtimes[i].method,
                vtimes[i].target, vtimes[i].sel, vtimes[i].n, vtimes[i].ns / 1e3 / (double)vtimes[i].n,
                (double)vtimes[i].refined / (double)vtimes[i].n, (double)vtimes[i].exact / (double)vtimes[i].n);
        if (vtimes[i].groups) { /* (a level above the lists: products with groups and with lists) */
            fprintf(stderr, ", groups %.0f, their lists scored %.1f", (double)vtimes[i].groups / (double)vtimes[i].n,
                    (double)vtimes[i].lists / (double)vtimes[i].n);
        }
        fprintf(stderr, "\n");
    }
}
static void vtime_put(const char *method, double target, double sel, double ns);
static void vtime_add(const char *method, double target, double sel, double ns) {
    pthread_mutex_lock(&vtime_lock);
    vtime_put(method, target, sel, ns);
    pthread_mutex_unlock(&vtime_lock);
}
static void vtime_put(const char *method, double target, double sel, double ns) {
    int i = 0;
    sel = round(sel * 1000) / 1000;
    while (i < nvt && !(vtimes[i].method == method && vtimes[i].target == target && vtimes[i].sel == sel)) i++;
    if (i == nvt) {
        if (nvt == 32) return;
        if (!nvt) atexit(vtime_dump);
        vtimes[nvt++] = (VTime){method, target, sel, 0, 0, 0, 0, 0, 0};
    }
    vtimes[i].ns += ns;
    vtimes[i].n++;
    vtimes[i].refined += ivf_walk_refined, vtimes[i].exact += ivf_walk_exact;
    vtimes[i].groups += ivf_tree_groups, vtimes[i].lists += ivf_tree_lists;
    ivf_walk_refined = ivf_walk_exact = 0;
    ivf_tree_groups = ivf_tree_lists = 0;
}
static double thread_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
    return (double)ts.tv_sec * 1e9 + (double)ts.tv_nsec;
}

/* The rows without a distance that the caller of vindex_topk asks for. */
static void none_too(const Ivf *ix, int col, VecNone *none, const IvfStats *st, Arena *a) {
    if (none->want == NONE_ALL ? st->none : none->want == NONE_ZERO ? st->nzero : 0) none->pos = ivf_none(ix, col, none->want == NONE_ZERO, a, &none->n);
}

bool vindex_topk(Db *db, const Table *t, int col, bool l2, const float *q, uint32_t dims, size_t k, IvfKeep keep,
                 void *ud, double sel, const ColTests *tests, Arena *a, uint32_t **pos, size_t *n, VecNone *none,
                 const char **name, const char **method, IvfStats *st) {
    size_t it = 0;
    const HmEntry *he;
    while (hm_next(&db->vindexes, &it, &he)) {
        VecIndex *vi = he->value;
        if (vi->col != col || vi->l2 != l2 || strncmp(vi->method, "ivf", 3) != 0 ||
            ascii_casecmp_n(vi->table, strlen(vi->table), t->name, strlen(t->name)) != 0) {
            continue;
        }
        Ivf *ix = index_data(db, vi, t); /* (after opening a file: built on first use) */
        if (!ix) return false;
        *name = vi->name;
        *method = vi->method;
        static _Thread_local int timing = -1; /* (per thread: sessions search at the same time) */
        if (timing < 0) timing = getenv("MINIDB_VTIME") != NULL;
        const char *label = vi->method;
        if (timing && (groups_ab() || ivf_sample_mode() == 2 || ivf_scan_mode() == 2 || ivf_centred_mode() == 2)) {
            static _Thread_local unsigned searches;
            const unsigned pair = searches / 2, first = searches++ % 2 == 0;
            const bool other = (pair % 2 == 0) != first;
            if (ivf_centred_mode() == 2) { /* (MINIDB_LIST_CODES=ab: the bounds of the lists' int8 copies, ivf_lists.c) */
                ivf_centred_plain = other;
                label = other ? "list codes int8" : "list codes centred";
            } else if (groups_ab()) {
                ivf_groups_skip = other;
                label = other ? "without groups" : "with groups";
            } else if (ivf_sample_mode() == 2) { /* (MINIDB_IVF_SAMPLE=ab: the estimate's sample, ivf_est.h IvfEst.rel) */
                ivf_sample_lists = other;
                label = other ? "sample and lists" : "sample relative";
            } else { /* (MINIDB_IVF_SCAN=ab: the scan of the first codes, ivf_bits.h; set before
                      * search_mode, which takes the slack measured with that scan) */
                ivf_scan_planes = other;
                label = other ? "scan by planes" : "scan by tables";
            }
        }
        IvfMode mode = search_mode(vi, ix, t, k, sel, tests);
        /* the column's int8 copy (an approximate search has better codes
         * and does not need it) */
        const bool est = ivf_estimates(ix, &mode);
        VCache *vc = est ? (mode.first ? vcache_peek((Table *)t, col, l2) : NULL) : t->rows.len >= 16384 ? vcache_get((Table *)t, col, l2) : vcache_peek((Table *)t, col, l2);
        /* (without one the rows that pass get exact distances: a twentieth of them at most) */
        if (est && !vc && sel > 0.05) mode.first = false;
        VcQuery vq;
        bool have = vc && vcache_query(vc, q, dims, &vq);
        if (timing) { /* (what measuring a slack counted, at CREATE or just now, is not this search's) */
            ivf_walk_refined = ivf_walk_exact = 0;
            ivf_tree_groups = ivf_tree_lists = 0;
        }
        double t0 = timing ? thread_ns() : 0;
        bool ok = ivf_search(ix, t, col, q, dims, k, keep, ud, a, pos, n, st, have ? &vq : NULL, &mode);
        if (timing) vtime_add(label, vector_recall(), sel, thread_ns() - t0);
        ivf_groups_skip = ivf_sample_lists = ivf_scan_planes = ivf_centred_plain = false;
        if (have) vcache_query_free(&vq);
        if (ok) none_too(ix, col, none, st, a);
        return ok;
    }
    Ivf *ix = vclusters_get(t, col, l2);
    VCache *vc = ix ? vcache_peek((Table *)t, col, l2) : NULL;
    VcQuery vq;
    if (!vc || !vcache_query(vc, q, dims, &vq)) return false;
    *name = *method = NULL;
    const IvfMode mode = {.share = sel, .tests = tests}; /* (exact) */
    bool ok = ivf_search(ix, t, col, q, dims, k, keep, ud, a, pos, n, st, &vq, &mode);
    vcache_query_free(&vq);
    if (ok) none_too(ix, col, none, st, a);
    return ok;
}

/* The column that vindex_first_scan told this thread to scan, in that statement. */
static _Thread_local struct {
    const Table *t;
    int col;
    uint64_t statement;
} scanned;

bool vindex_scan_now(const Table *t, int col) { return scanned.t == t && scanned.col == col && scanned.statement == colidx_statement(); }

bool vindex_first_scan(Db *db, Table *t, int col, bool l2) {
    enum { MOST = 1 << 24 /* numbers */, TIMES = 4 /* scans take about a fifth as long as the index each */ };
    uint64_t *seen = &t->cols[col].searched;
    if (t->origin) { /* (a stand-in is gone after the statement) */
        scanned.t = t, scanned.col = col, scanned.statement = colidx_statement();
        return true;
    }
    if (!db || db->hub || db->plan || !t->uid || t->cols[col].vec_dims <= 0 || t->rows.len > (size_t)MOST / (size_t)t->cols[col].vec_dims || __atomic_load_n(seen, __ATOMIC_RELAXED) >= TIMES) return false;
    size_t it = 0;
    const VecIndex *vi = next_on(db, t, col, &it);
    while (vi && vi->l2 != l2) vi = next_on(db, t, col, &it);
    CacheSet *cs = vi ? cache_use(t) : NULL;
    if (!cs) return false;
    cache_build_lock(cs);
    const bool there = *cache_ivf(cs, vi->seq) != NULL || vcache_peek(t, col, l2) != NULL;
    cache_build_unlock(cs);
    __atomic_fetch_add(seen, there ? TIMES : 1, __ATOMIC_RELAXED);
    if (!there) scanned.t = t, scanned.col = col, scanned.statement = colidx_statement();
    return !there;
}

/* The data of an ivf index on t.col, or its automatic clusters, up to
 * date; NULL if there are neither. */
static Ivf *ivf_of(Db *db, const Table *t, int col, bool l2) {
    if (vindex_first_scan(db, (Table *)t, col, l2)) return NULL;
    size_t it = 0;
    const HmEntry *he;
    while (hm_next(&db->vindexes, &it, &he)) {
        VecIndex *vi = he->value;
        if (vi->col == col && vi->l2 == l2 && strncmp(vi->method, "ivf", 3) == 0 &&
            ascii_casecmp_n(vi->table, strlen(vi->table), t->name, strlen(t->name)) == 0) {
            return index_data(db, vi, t);
        }
    }
    return vclusters_get(t, col, l2);
}

bool vindex_within_look(Db *db, const Table *t, int col, bool l2, const float *q, uint32_t dims, double within, Arena *a, size_t *rows,
                        uint32_t **some, size_t *n) {
    Ivf *ix = ivf_of(db, t, col, l2);
    const IvfMode mode = {.share = 1, .range = true, .within = within, .look = true};
    IvfStats st;
    if (!ix || !ivf_search(ix, t, col, q, dims, 1, NULL, NULL, a, some, n, &st, NULL, &mode)) return false;
    *rows = st.rows_tested;
    return true;
}

bool vindex_within(Db *db, const Table *t, int col, bool l2, const float *q, uint32_t dims, double within, Arena *a,
                   uint32_t **pos, size_t *n) {
    Ivf *ix = ivf_of(db, t, col, l2);
    if (!ix) return false;
    VCache *vc = vcache_peek((Table *)t, col, l2);
    VcQuery vq;
    const bool have = vc && vcache_query(vc, q, dims, &vq);
    const IvfMode mode = {.share = 1, .range = true, .within = within};
    IvfStats st;
    const bool ok = ivf_search(ix, t, col, q, dims, 1, NULL, NULL, a, pos, n, &st, have ? &vq : NULL, &mode);
    if (have) vcache_query_free(&vq);
    return ok;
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

const char *vindex_table(Db *db, const char *name) {
    void *v = NULL;
    return hm_get(&db->vindexes, name, strlen(name), &v) ? ((const VecIndex *)v)->table : NULL;
}

bool exec_drop_index(Db *db, DropIndex *d, Output *out, DbError *err) {
    void *v = NULL;
    const Table *t = d->schema ? index_table(db, d->name) : NULL;
    const bool elsewhere = schema_mismatch(t, d->schema);
    if (elsewhere || !hm_remove(&db->vindexes, d->name, strlen(d->name), &v)) {
        if (!elsewhere && drop_plain_index(db, d->name)) {
            out_changes(out, 0);
            return true;
        }
        if (d->if_exists) {
            out_changes(out, 0);
            return true;
        }
        db_error(err, "no_such_index", d->name_off, "no such index: %s%s", schema_prefix(d->schema), d->name);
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

void vindex_encode(const HashMap *vindexes, StrBuf *sb) {
    VecIndex **v = xmalloc(sizeof(VecIndex *) * (vindexes->len + 1));
    size_t it = 0, n = 0;
    const HmEntry *he;
    while (hm_next(vindexes, &it, &he)) {
        if (!((const VecIndex *)he->value)->temp) v[n++] = he->value;
    }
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

bool vindex_decode(HashMap *out, Dec *d, Arena *a) {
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
    vindex_map_free(out);
    *out = fresh;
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
