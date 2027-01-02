/* Method ivf_rank: how far below their error bounds a search may trust the
 * short codes for a recall target, measured on rows of the table used as
 * queries (IvfMode.slack; ivf_walk.c rank_walk). */
#include "ivf_int.h"

#include <stdlib.h>
#include <string.h>

#include "util.h"

enum { SAMPLES = 40 };

/* The scales tried, smallest first: the codes' error bounds times this. */
static const float LADDER[] = {0.3f, 0.4f, 0.5f, 0.6f, 0.7f, 0.85f, 1.0f};
enum { NLADDER = sizeof LADDER / sizeof *LADDER };

/* Recall margin over the target (40 queries x 10 neighbours: the mean's
 * standard error is ~0.005 at 0.95; other queries than rows sit farther). */
static const double MARGIN = 0.025;

static bool found(const uint32_t *pos, size_t n, uint32_t p) {
    for (size_t i = 0; i < n; i++) {
        if (pos[i] == p) return true;
    }
    return false;
}

/* The sample queries (rows spread over the table) and their exact
 * neighbours, the query row itself left out. */
typedef struct Sample {
    const float *q;
    uint32_t self, *truth;
    size_t nt, want;
} Sample;

static size_t samples_make(Ivf *ix, const Table *t, int col, size_t k, Arena *a, Sample *out) {
    size_t n = ivf_some(ix), want = n < SAMPLES ? n : SAMPLES, m = 0;
    /* the column's int8 copy, if there is one, bounds the exact searches
     * (without it a row as query costs ~3 ms on 1M rows, with it ~0.5) */
    VCache *vc = vcache_peek((Table *)t, col, ix->l2);
    for (size_t s = 0; s < want; s++) {
        if (ivf_stop_asked()) break;
        uint32_t qpos = ivf_some_slot(ix, (s * n + n / 3) / want);
        const IvfEntry *qe = &ix->ent[qpos];
        if (!qe->row || qe->list == UINT32_MAX) continue;
        Sample *x = &out[m];
        x->q = qe->row->vals[col].u.v;
        x->self = slots_pos(&ix->slots, qpos);
        IvfStats st;
        VcQuery vq;
        bool have = vc && vcache_query(vc, x->q, ix->dims, &vq);
        bool ok = ivf_search(ix, t, col, x->q, ix->dims, k + 1, NULL, NULL, a, &x->truth, &x->nt, &st, have ? &vq : NULL, NULL);
        if (have) vcache_query_free(&vq);
        if (!ok) continue;
        x->want = 0;
        for (size_t i = 0; i < x->nt; i++) x->want += x->truth[i] != x->self;
        m += x->want > 0;
    }
    return m;
}

/* The mean recall of ladder step l on the samples. */
static double recall_at(Ivf *ix, const Table *t, int col, size_t k, int rank, double miss, const Sample *sm, size_t ns,
                        int l) {
    Arena a;
    arena_init(&a, 1 << 20);
    double sum = 0;
    for (size_t s = 0; s < ns; s++) {
        if (ivf_stop_asked()) break;
        arena_reset(&a);
        IvfMode m = {.miss = miss, .share = 1, .rank = rank, .slack = LADDER[l]};
        uint32_t *got;
        size_t ng, hit = 0;
        IvfStats st;
        if (!ivf_search(ix, t, col, sm[s].q, ix->dims, k + 1, NULL, NULL, &a, &got, &ng, &st, NULL, &m)) continue;
        for (size_t i = 0; i < sm[s].nt; i++) {
            if (sm[s].truth[i] != sm[s].self) hit += found(got, ng, sm[s].truth[i]);
        }
        sum += (double)hit / (double)sm[s].want;
    }
    arena_free(&a);
    return ns ? sum / (double)ns : 0;
}

static bool cached(const Ivf *ix, double target, size_t k, size_t rows, float *slack) {
    for (int i = 0; i < ix->nrank_cal; i++) {
        const IvfRankCal *c = &ix->rank_cal[i];
        /* (one scale per target, whatever k it was measured with: the
         * ranking keeps 3k + 10 or 5k + 20 rows, so it scales with k) */
        (void)k;
        if (c->target == target && c->planes == !ivf_by_tables(ix) && rows <= c->rows + c->rows / 4 && rows >= c->rows - c->rows / 4) {
            *slack = c->slack;
            return true;
        }
    }
    return false;
}

void ivf_rank_calibrate(Ivf *ix, const Table *t, int col, size_t k, const double *targets, const int *ranks,
                        const double *misses, int n) {
    size_t rows = t->rows.len;
    Arena a;
    arena_init(&a, 1 << 20);
    Sample sm[SAMPLES];
    size_t ns = 0;
    bool made = false;
    for (int j = 0; j < n; j++) {
        float have;
        if (cached(ix, targets[j], k, rows, &have)) continue;
        if (!made) ns = samples_make(ix, t, col, k, &a, sm), made = true; /* (once for all targets) */
        /* (at 0.99 the margin is half of what may be missed) */
        double goal = targets[j] + (MARGIN < (1 - targets[j]) / 2 ? MARGIN : (1 - targets[j]) / 2);
        /* the smallest step that reaches the goal, by bisection (recall
         * grows with the step); the last step means the bounds as they are */
        int lo = 0, hi = NLADDER - 1;
        while (ns && lo < hi) {
            int mid = (lo + hi) / 2;
            if (recall_at(ix, t, col, k, ranks[j], misses[j], sm, ns, mid) >= goal) hi = mid;
            else lo = mid + 1;
        }
        if (ivf_stop_asked()) break; /* (measured on a part of the samples: nothing is kept) */
        if (ix->nrank_cal == IVF_RANK_CALS) ix->nrank_cal = 0; /* (a few targets at a time) */
        ix->rank_cal[ix->nrank_cal++] = (IvfRankCal){targets[j], k, rows, ns ? LADDER[lo] : 1, !ivf_by_tables(ix)};
    }
    arena_free(&a);
}

size_t ivf_first_depth(Ivf *ix, const Table *t, int col) {
    /* queries per depth, and how many of them may have to read more */
    static const struct {
        size_t rows;
        int looks, misses;
    } DEPTHS[] = {{32, 12, 1}, {256, 12, 1}, {2048, 6, 0}};
    const size_t rows = t->rows.len;
    if (ix->first_rows && rows <= ix->first_rows + ix->first_rows / 4 && rows >= ix->first_rows - ix->first_rows / 4) return ix->first_depth;
    const size_t n = ivf_some(ix);
    size_t depth = 0;
    Arena a;
    arena_init(&a, 1 << 20);
    for (size_t d = 0; d < sizeof DEPTHS / sizeof *DEPTHS && DEPTHS[d].rows < n / 4; d++) {
        const size_t looks = (size_t)DEPTHS[d].looks;
        int missed = 0;
        for (size_t s = 0; s < looks && missed <= DEPTHS[d].misses; s++) {
            if (ivf_stop_asked()) break;
            arena_reset(&a);
            const IvfEntry *e = &ix->ent[ivf_some_slot(ix, (s * n + n / 5) / looks)];
            if (!e->row || e->list == UINT32_MAX) continue;
            const float *q = e->row->vals[col].u.v;
            const IvfMode m = {.share = 1, .most = IVF_FIRST_LISTS, .look = true};
            uint32_t *pos;
            size_t got;
            IvfStats st;
            missed += !ivf_search(ix, t, col, q, ix->dims, DEPTHS[d].rows, NULL, NULL, &a, &pos, &got, &st, NULL, &m);
        }
        if (missed > DEPTHS[d].misses) break;
        depth = DEPTHS[d].rows;
    }
    arena_free(&a);
    if (ivf_stop_asked()) return 0; /* (measured in part: nothing is kept) */
    ix->first_rows = rows ? rows : 1;
    ix->first_depth = depth;
    return depth;
}

static void ahead_drop(Ivf *ix) {
    ivf_est_free(ix->est);
    ix->est = NULL;
    ix->est_rows = 0;
    ix->nrank_cal = 0;
    ix->first_rows = ix->first_depth = 0;
    ix->ahead = false;
}

static bool ahead_for(const Ivf *ix, const Table *t) {
    return ix->ahead_version == t->version && ix->ahead_rows == t->rows.len;
}

bool ivf_ahead_begin(Ivf *ix, const Table *t) {
    if (ix->ahead && !ahead_for(ix, t)) ahead_drop(ix);
    if (ix->ahead) return true;
    if (!ivf_in_sync(ix, t)) return false;
    /* (numbers of an index that was dropped stay as they are; dead slots:
     * ivf_est_make would pack them, and rows that come later would get
     * other slots than without it) */
    if (ix->est || ix->est_rows || ix->nrank_cal || ix->first_rows || ix->cal_rows || ix->slots.dead.len) return false;
    ix->ahead = true;
    ix->ahead_version = t->version;
    ix->ahead_rows = t->rows.len;
    return true;
}

void ivf_ahead_settle(Ivf *ix, const Table *t, bool same) {
    if (ix->ahead && (!same || !ahead_for(ix, t))) ahead_drop(ix);
    ix->ahead = false;
}

float ivf_rank_slack(Ivf *ix, const Table *t, int col, double target, size_t k, int rank, double miss) {
    float slack;
    if (!cached(ix, target, k, t->rows.len, &slack)) {
        ivf_rank_calibrate(ix, t, col, k, &target, &rank, &miss, 1);
        if (!cached(ix, target, k, t->rows.len, &slack)) slack = 1;
    }
    return slack;
}
