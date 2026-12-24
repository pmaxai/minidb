/* The rows of two words that stand next to each other, for phrases
 * (fts_index_int.h). They are kept as runs: the pairs of a range of slots,
 * sorted, one range after the other. Rows that are tokenized get a small
 * run right away, statement by statement (fts_pairs_grown), and a large one
 * in place of the small ones once there are enough: a load ends with its
 * pairs made, and each was sorted twice. In the rows after the last run
 * (few; or all rows of an index that came from the file) a search finds
 * its pair from the rows that hold both words; once that has cost half as
 * much as their runs would, the runs are made. What a search asked for is
 * kept as the pair's own list, which follows the rows from then on. */
#include "fts_index_int.h"

#include <stdlib.h>
#include <string.h>

#include "fts_cold.h"
#include "threads.h"

enum { PAIRS_OFF, PAIRS_LAZY, PAIRS_RUNS };
enum {
    SMALL_RUNS = 48,   /* more small runs than these become one */
    HALF_OF_RUN_NS = 7 /* half of what make_run takes per word of the rows */
};

static int pairs_mode(void) {
    static _Thread_local int mode = -1;
    if (mode < 0) {
        const char *e = getenv("MINIDB_FTS_PAIRS");
        mode = !e ? PAIRS_RUNS : strcmp(e, "0") == 0 ? PAIRS_OFF : strcmp(e, "lazy") == 0 ? PAIRS_LAZY : PAIRS_RUNS;
    }
    return mode;
}

bool fts_pairs_on(void) { return pairs_mode() != PAIRS_OFF; }

/* The words of the rows of a large run: small ones are replaced when they
 * have as many (MINIDB_FTS_RUN_TOKENS: another size, for measurements and
 * for tests, which reach every kind of run with few rows). */
static uint64_t run_tokens(void) {
    static uint64_t set;
    uint64_t n = __atomic_load_n(&set, __ATOMIC_RELAXED);
    if (!n) {
        const char *e = getenv("MINIDB_FTS_RUN_TOKENS");
        const long long v = e ? atoll(e) : 0;
        n = v > 0 ? (uint64_t)v : 200000;
        __atomic_store_n(&set, n, __ATOMIC_RELAXED);
    }
    return n;
}

/* Fewer words after the runs get no run: they are read when a phrase asks. */
static uint64_t small_tokens(void) { return run_tokens() / 100 + 1; }

/* ---- lists of their own ---- */

static size_t slot_of(const FtsPairs *p, uint64_t key) {
    size_t i = (size_t)(key * 0x9E3779B97F4A7C15ull >> 23) & (p->cap - 1);
    while (p->key[i] && p->key[i] != key) i = (i + 1) & (p->cap - 1);
    return i;
}

static uint64_t key_of(uint32_t a, uint32_t b) { return ((uint64_t)a << 32 | b) + 1; }

static PairPost *own_list(const FtsPairs *p, uint32_t a, uint32_t b) {
    if (!p->n) return NULL;
    const size_t i = slot_of(p, key_of(a, b));
    return p->key[i] ? &p->lists.items[p->val[i]] : NULL;
}

/* A list for a pair that has none; what is in it is the pair's from here on. */
static PairPost *new_list(FtsPairs *p, uint32_t a, uint32_t b, PairPost list) {
    if ((p->n + 1) * 2 > p->cap) {
        const FtsPairs was = *p;
        p->cap = was.cap ? was.cap * 2 : 256;
        p->key = xcalloc(p->cap, sizeof *p->key);
        p->val = xcalloc(p->cap, sizeof *p->val);
        for (size_t i = 0; i < was.cap; i++) {
            if (!was.key[i]) continue;
            const size_t at = slot_of(p, was.key[i]);
            p->key[at] = was.key[i];
            p->val[at] = was.val[i];
        }
        free(was.key);
        free(was.val);
    }
    const size_t at = slot_of(p, key_of(a, b));
    p->key[at] = key_of(a, b);
    p->val[at] = (uint32_t)p->lists.len;
    p->n++;
    vec_push(&p->lists, list);
    return &p->lists.items[p->lists.len - 1];
}

void fts_pair_put(FtsIndex *ix, uint32_t a, uint32_t b, uint32_t *pos, uint16_t *tf, uint32_t n) {
    PairPost *p = own_list(&ix->pairs, a, b);
    const PairPost list = {.n = n, .cap = n + 1, .pos = pos, .tf = tf};
    if (!p) {
        new_list(&ix->pairs, a, b, list);
        return;
    }
    free(p->pos);
    free(p->tf);
    *p = list;
}

/* ---- runs ---- */

static void run_free(PairRun *r) {
    if (!r) return;
    free(r->key);
    free(r->every);
    free(r->start);
    free(r->pos);
    free(r->tf);
    free(r);
}

/* n records sorted by their bits from `low` on, a byte at a time from the
 * lowest (stable); returns the one of the two arrays that has them. */
static uint64_t *sort_records(uint64_t *rec, uint64_t *tmp, size_t n, int low) {
    enum { BYTES = 8 };
    static _Thread_local uint32_t count[BYTES][256];
    const int bytes = (64 - low + 7) / 8;
    memset(count, 0, sizeof count);
    for (size_t i = 0; i < n; i++) { /* (three bytes hold the ids of 4096 terms) */
        const uint64_t r = rec[i] >> low;
        count[0][r & 255]++;
        count[1][r >> 8 & 255]++;
        count[2][r >> 16 & 255]++;
        for (int d = 3; d < bytes; d++) count[d][r >> (8 * d) & 255]++;
    }
    for (int d = 0; d < bytes; d++) {
        const int shift = low + 8 * d;
        if (!n || count[d][rec[0] >> shift & 255] == n) continue; /* (the same in all) */
        uint32_t sum = 0;
        for (int v = 0; v < 256; v++) {
            const uint32_t c = count[d][v];
            count[d][v] = sum;
            sum += c;
        }
        for (size_t i = 0; i < n; i++) tmp[count[d][rec[i] >> shift & 255]++] = rec[i];
        uint64_t *was = rec;
        rec = tmp;
        tmp = was;
    }
    return rec;
}

/* The bits that hold every term's id. */
static int term_bits(const FtsIndex *ix) {
    const uint64_t nterms = ix->byid.len;
    return nterms <= 2 ? 1 : 64 - __builtin_clzll(nterms - 1);
}

/* The pairs of the slots from … to − 1, from the forward index. One record
 * per neighbour: both ids and the slot (counted from `from`) in 64 bits, in
 * the order of the rows; a stable sort by the ids leaves each pair's rows
 * ascending. NULL: they do not fit (large_runs makes shorter ones). Reads
 * the index only: several threads make runs side by side. */
static PairRun *make_run(const FtsIndex *ix, uint32_t from, uint32_t to, bool *tf_full) {
    const size_t w = (size_t)ix->ncols + 1;
    const uint32_t *ids = ix->ids.items;
    const int tbits = term_bits(ix), sbits = 64 - 2 * tbits;
    if (sbits < 1 || (uint64_t)(to - from) > 1ull << sbits) return NULL;
    size_t n = 0;
    for (size_t s = from; s < to; s++) {
        const size_t *cs = ix->cs.items + s * w;
        for (int c = 0; ix->slots.row[s] && c < ix->ncols; c++) n += cs[c + 1] - cs[c] > 1 ? cs[c + 1] - cs[c] - 1 : 0;
    }
    if (n >= UINT32_MAX) return NULL;
    uint64_t *rec = xmalloc(sizeof *rec * (n + 1)), *tmp = xmalloc(sizeof *tmp * (n + 1));
    size_t at = 0;
    for (size_t s = from; s < to; s++) {
        const size_t *cs = ix->cs.items + s * w;
        for (int c = 0; ix->slots.row[s] && c < ix->ncols; c++) {
            for (size_t k = cs[c] + 1; k < cs[c + 1]; k++) {
                rec[at++] = (uint64_t)ids[k - 1] << (tbits + sbits) | (uint64_t)ids[k] << sbits | (s - from);
            }
        }
    }
    const uint64_t *v = sort_records(rec, tmp, n, sbits);
    PairRun *run = xcalloc(1, sizeof *run);
    run->from = from;
    run->to = to;
    run->n = (uint32_t)n;
    run->key = xmalloc(sizeof *run->key * (n + 1));
    run->start = xmalloc(sizeof *run->start * (n + 2));
    run->pos = xmalloc(sizeof *run->pos * (n + 1));
    run->tf = xmalloc(sizeof *run->tf * (n + 1));
    const uint64_t slot_mask = (1ull << sbits) - 1, term_mask = (1ull << tbits) - 1;
    uint32_t np = 0, rows = 0;
    for (size_t i = 0; i < n; i++) {
        const uint64_t pair = v[i] >> sbits;
        const uint32_t s = from + (uint32_t)(v[i] & slot_mask);
        const bool same = i && pair == v[i - 1] >> sbits;
        if (!same) run->key[np] = pair >> tbits << 32 | (pair & term_mask), run->start[np++] = rows;
        if (!same || s != run->pos[rows - 1]) run->pos[rows] = s, run->tf[rows++] = 1;
        else if (run->tf[rows - 1] == UINT16_MAX) *tf_full = true;
        else run->tf[rows - 1]++;
    }
    free(rec);
    free(tmp);
    run->start[np] = rows;
    run->npairs = np;
    run->key = xrealloc(run->key, sizeof *run->key * ((size_t)np + 1));
    run->start = xrealloc(run->start, sizeof *run->start * ((size_t)np + 1));
    run->pos = xrealloc(run->pos, sizeof *run->pos * ((size_t)rows + 1));
    run->tf = xrealloc(run->tf, sizeof *run->tf * ((size_t)rows + 1));
    const size_t nevery = ((size_t)np >> PAIR_STEP) + 1;
    run->every = xmalloc(sizeof *run->every * nevery);
    for (size_t j = 0; j << PAIR_STEP < np; j++) run->every[j] = run->key[j << PAIR_STEP];
    return run;
}

/* The number of pair (a, b) in each run, into no; −1: none of its rows had
 * it. All runs take each step together, so that what one waits for from
 * memory is on its way while the others are looked at. Returns in how many
 * runs it is. */
static size_t pair_nos(const FtsPairs *p, uint32_t a, uint32_t b, long *no) {
    const uint64_t key = (uint64_t)a << 32 | b;
    const size_t nruns = p->runs.len;
    PairRun *const *runs = p->runs.items;
    size_t in = 0, left = 0;
    for (size_t r = 0; r < nruns; r++) __builtin_prefetch(runs[r]);
    /* no[r]: the last of every[] not above key, by halving what is before hi (kept in no's place while it is looked for) */
    size_t *hi = xmalloc(sizeof *hi * (nruns + 1));
    for (size_t r = 0; r < nruns; r++) {
        no[r] = 0;
        hi[r] = ((size_t)runs[r]->npairs + (1u << PAIR_STEP) - 1) >> PAIR_STEP;
        if (hi[r] > 1) __builtin_prefetch(&runs[r]->every[hi[r] / 2]), left++;
    }
    while (left) {
        for (size_t r = 0; r < nruns; r++) {
            if (hi[r] - (size_t)no[r] <= 1) continue;
            const size_t mid = (size_t)no[r] + (hi[r] - (size_t)no[r]) / 2;
            if (runs[r]->every[mid] <= key) no[r] = (long)mid;
            else hi[r] = mid;
            if (hi[r] - (size_t)no[r] > 1) __builtin_prefetch(&runs[r]->every[(size_t)no[r] + (hi[r] - (size_t)no[r]) / 2]);
            else __builtin_prefetch(&runs[r]->key[(size_t)no[r] << PAIR_STEP]), left--;
        }
    }
    free(hi);
    for (size_t r = 0; r < nruns; r++) {
        const PairRun *run = runs[r];
        const size_t from = (size_t)no[r] << PAIR_STEP, end = from + (1u << PAIR_STEP) < run->npairs ? from + (1u << PAIR_STEP) : run->npairs;
        no[r] = -1;
        for (size_t i = from; i < end && run->key[i] <= key; i++) {
            if (run->key[i] == key) no[r] = (long)i;
        }
        if (no[r] >= 0) __builtin_prefetch(&run->start[no[r]]), in++;
    }
    return in;
}

/* The words of the live rows that came after the last run (about: rows
 * that went since then were counted, too). */
static uint64_t loose_tokens(const FtsIndex *ix) {
    return ix->ntok > ix->pairs.ntok_at ? (uint64_t)(ix->ntok - ix->pairs.ntok_at) : 0;
}

static void push_run(FtsIndex *ix, PairRun *run, bool small) {
    FtsPairs *p = &ix->pairs;
    run->small = small;
    vec_push(&p->runs, run);
    p->covered = run->to;
    if (small) p->nsmall++, p->small_n += run->n;
    else p->large_n += run->n;
}

/* The small runs go; their slots are after the runs again. */
static void drop_small(FtsPairs *p) {
    for (; p->nsmall; p->nsmall--) {
        PairRun *run = vec_pop(&p->runs);
        p->covered = run->from;
        run_free(run);
    }
    p->small_n = 0;
}

/* Some of the runs that large_runs makes: those of the slots edge[i] …
 * edge[i + 1] − 1 for i from `from` to `to` − 1. */
typedef struct RunJob {
    const FtsIndex *ix;
    const uint32_t *edge;
    PairRun **out;
    size_t from, to;
    bool tf_full;
} RunJob;

static void *runs_run(void *job) {
    RunJob *j = job;
    for (size_t i = j->from; i < j->to; i++) j->out[i] = make_run(j->ix, j->edge[i], j->edge[i + 1], &j->tf_full);
    return NULL;
}

/* Large runs for the slots of the small ones and all after them, about
 * run_tokens() words each, made side by side where there are several. */
static void large_runs(FtsIndex *ix) {
    FtsPairs *p = &ix->pairs;
    const uint64_t words = p->small_n + loose_tokens(ix);
    drop_small(p);
    const size_t from = p->covered, rows = ix->slots.n - from;
    const int sbits = 64 - 2 * term_bits(ix);
    if (!rows || sbits < 1) return;
    size_t nruns = (size_t)(words / run_tokens());
    if (sbits < 32 && nruns < (rows >> sbits) + 1) nruns = (rows >> sbits) + 1; /* (a run's slots in its records) */
    if (nruns < 1) nruns = 1;
    if (nruns > rows) nruns = rows;
    uint32_t *edge = xmalloc(sizeof *edge * (nruns + 1));
    PairRun **out = xcalloc(nruns, sizeof *out);
    for (size_t i = 0; i <= nruns; i++) edge[i] = (uint32_t)(from + rows * i / nruns);
    int nt = threads_shared_jobs();
    if ((size_t)nt > nruns) nt = (int)nruns;
    RunJob *jobs = xmalloc(sizeof *jobs * (size_t)nt);
    for (int k = 0; k < nt; k++) {
        jobs[k] = (RunJob){ix, edge, out, nruns * (size_t)k / (size_t)nt, nruns * (size_t)(k + 1) / (size_t)nt, false};
    }
    threads_shared(jobs, sizeof *jobs, nt, runs_run);
    for (int k = 0; k < nt; k++) {
        if (jobs[k].tf_full) ix->tf_full = true; /* (written only when it happens: others read it without the lock) */
    }
    size_t made = 0;
    while (made < nruns && out[made]) push_run(ix, out[made++], false);
    for (size_t i = made; i < nruns; i++) run_free(out[i]); /* (one that could not be made ends them) */
    free(jobs);
    free(out);
    free(edge);
}

/* A small run for the slots after the runs; too many small ones become
 * one. */
static void small_run(FtsIndex *ix) {
    FtsPairs *p = &ix->pairs;
    uint32_t from = p->covered;
    if (p->nsmall >= SMALL_RUNS) {
        drop_small(p);
        from = p->covered;
    }
    bool full = false;
    PairRun *run = make_run(ix, from, (uint32_t)ix->slots.n, &full);
    if (!run) return;
    if (full) ix->tf_full = true;
    push_run(ix, run, true);
}

/* Runs for the rows after the last one: a small one, or large ones in
 * place of all small ones when these have a large one's words and a
 * sixteenth of what is in large ones (their number grows with the
 * logarithm of the table). */
static void cover(FtsIndex *ix) {
    FtsPairs *p = &ix->pairs;
    const uint64_t small = p->small_n + loose_tokens(ix);
    if (small >= run_tokens() && small >= p->large_n / 16) large_runs(ix);
    else small_run(ix);
    if (p->covered < ix->slots.n) return; /* (could not be made) */
    p->ntok_at = ix->ntok;
    p->work = 0;
    p->lazy = false;
}

void fts_pairs_grown(FtsIndex *ix) {
    FtsPairs *p = &ix->pairs;
    if (p->lazy || ix->tf_full || pairs_mode() != PAIRS_RUNS) return;
    if (loose_tokens(ix) >= small_tokens()) cover(ix);
}

size_t fts_pairs_runs(const FtsIndex *ix, size_t *small, uint32_t *covered) {
    if (small) *small = ix->pairs.nsmall;
    if (covered) *covered = ix->pairs.covered;
    return ix->pairs.runs.len;
}

void fts_pairs_free(FtsPairs *p) {
    for (size_t i = 0; i < p->lists.len; i++) {
        free(p->lists.items[i].pos);
        free(p->lists.items[i].tf);
    }
    vec_free(&p->lists);
    free(p->key);
    free(p->val);
    for (size_t i = 0; i < p->runs.len; i++) run_free(p->runs.items[i]);
    vec_free(&p->runs);
    *p = (FtsPairs){0};
}

/* ---- finding them ---- */

/* How often a is right before b in slot s. */
static uint32_t pair_in_row(const FtsIndex *ix, uint32_t s, uint32_t a, uint32_t b) {
    const size_t *cs = ix->cs.items + (size_t)s * ((size_t)ix->ncols + 1);
    const uint32_t *ids = ix->ids.items;
    uint32_t n = 0;
    for (int c = 0; c < ix->ncols; c++) {
        for (size_t k = cs[c] + 1; k < cs[c + 1]; k++) n += ids[k - 1] == a && ids[k] == b;
    }
    return n;
}

/* The rows of a right before b among those after the runs, found from the
 * rows there that hold both words (x_at, y_at: where these begin in the
 * lists of a and b): written to pos and tf (room for as many as the rarer
 * word has there); returns how many. */
static uint32_t find_loose(FtsIndex *ix, uint32_t a, uint32_t b, uint32_t x_at, uint32_t y_at, uint32_t *pos, uint16_t *tf) {
    const Posting *few = ix->byid.items[a], *many = ix->byid.items[b];
    uint32_t i = x_at, j = y_at, n = 0;
    if (few->n - i > many->n - j) few = ix->byid.items[b], many = ix->byid.items[a], i = y_at, j = x_at;
    for (; i < few->n; i++) {
        const uint32_t s = few->pos[i];
        uint32_t step = 1; /* (on to s in steps that double, then back by halves) */
        while (j + step < many->n && many->pos[j + step] < s) j += step, step *= 2;
        j += fts_list_find(many->pos + j, many->n - j < step + 1 ? many->n - j : step + 1, s);
        if (j == many->n) break;
        ix->pairs.work += 10;
        if (many->pos[j] != s) continue;
        ix->pairs.work += 45 + ix->len.items[s];
        const uint32_t k = pair_in_row(ix, s, a, b);
        if (!k) continue;
        if (k >= UINT16_MAX) ix->tf_full = true;
        pos[n] = s, tf[n++] = (uint16_t)(k < UINT16_MAX ? k : UINT16_MAX);
    }
    return n;
}

/* A list of its own for (a, b), which has none: its pieces in the runs one
 * after the other (their slots ascend from run to run), then the rows after
 * the runs. */
static PairPost *list_from_rows(FtsIndex *ix, uint32_t a, uint32_t b) {
    enum { ON_STACK = 64 };
    FtsPairs *p = &ix->pairs;
    const size_t nruns = p->runs.len;
    long stack[ON_STACK], *no = nruns > ON_STACK ? xmalloc(sizeof *no * nruns) : stack;
    size_t n = 0;
    if (pair_nos(p, a, b, no)) {
        for (size_t r = 0; r < nruns; r++) {
            if (no[r] < 0) continue;
            const PairRun *run = p->runs.items[r];
            const uint32_t at = run->start[no[r]];
            n += run->start[no[r] + 1] - at;
            __builtin_prefetch(run->pos + at);
            __builtin_prefetch(run->tf + at);
        }
    }
    const Posting *x = ix->byid.items[a], *y = ix->byid.items[b];
    const uint32_t x_at = fts_list_find(x->pos, x->n, p->covered), y_at = fts_list_find(y->pos, y->n, p->covered);
    const uint32_t x_loose = x->n - x_at, y_loose = y->n - y_at;
    PairPost list = {.n = 0, .cap = (uint32_t)n + (x_loose < y_loose ? x_loose : y_loose) + 2};
    list.pos = xmalloc(sizeof *list.pos * list.cap);
    list.tf = xmalloc(sizeof *list.tf * list.cap);
    for (size_t r = 0; n && r < nruns; r++) {
        if (no[r] < 0) continue;
        const PairRun *run = p->runs.items[r];
        const uint32_t at = run->start[no[r]], len = run->start[no[r] + 1] - at;
        memcpy(list.pos + list.n, run->pos + at, sizeof *list.pos * len);
        memcpy(list.tf + list.n, run->tf + at, sizeof *list.tf * len);
        list.n += len;
    }
    if (x_loose && y_loose) list.n += find_loose(ix, a, b, x_at, y_at, list.pos + list.n, list.tf + list.n);
    if (no != stack) free(no);
    return new_list(p, a, b, list);
}

bool fts_pair_find(FtsIndex *ix, uint32_t a, uint32_t b, const uint32_t **pos, const uint16_t **tf, size_t *n) {
    FtsPairs *p = &ix->pairs;
    const PairPost *own;
    if (ix->cold) { /* (one thread's own) */
        fts_cold_need_pair(ix, a, b);
        own = own_list(p, a, b);
    } else {
        cache_build_lock(ix->cset); /* (other threads read the index, too, and ask for pairs) */
        own = own_list(p, a, b);
        if (!own) {
            const uint64_t loose = loose_tokens(ix);
            if (p->covered < ix->slots.n && loose >= small_tokens() && p->work > loose * HALF_OF_RUN_NS) cover(ix);
            own = list_from_rows(ix, a, b);
        }
        cache_build_unlock(ix->cset);
    }
    if (!own) return false;
    /* (a list changes only when its rows do: nobody reads then) */
    *n = own->n;
    if (own->n) *pos = own->pos, *tf = own->tf;
    return !ix->tf_full;
}

/* ---- upkeep ---- */

/* The list to change for (a, b) in slot s; NULL: there is none to change
 * (a row after the runs is read when a phrase asks), or, with make false,
 * the pair has no rows. */
static PairPost *list_to_change(FtsIndex *ix, uint32_t a, uint32_t b, uint32_t s, bool make) {
    FtsPairs *p = &ix->pairs;
    PairPost *own = own_list(p, a, b);
    if (own || s >= p->covered) return own;
    bool any = make;
    if (!any) {
        long *no = xmalloc(sizeof *no * (p->runs.len + 1));
        any = pair_nos(p, a, b, no) > 0;
        free(no);
    }
    return any ? list_from_rows(ix, a, b) : NULL;
}

void fts_pair_add(FtsIndex *ix, uint32_t a, uint32_t b, uint32_t s) {
    PairPost *p = list_to_change(ix, a, b, s, true);
    if (!p) return;
    if (p->n == p->cap) {
        p->cap = p->cap ? p->cap * 2 : 2;
        p->pos = xrealloc(p->pos, sizeof *p->pos * p->cap);
        p->tf = xrealloc(p->tf, sizeof *p->tf * p->cap);
    }
    fts_list_count(ix, p->pos, p->tf, &p->n, s);
}

void fts_pair_drop(FtsIndex *ix, uint32_t a, uint32_t b, uint32_t s) {
    PairPost *p = list_to_change(ix, a, b, s, false);
    if (p) fts_list_drop(p->pos, p->tf, &p->n, s);
}
