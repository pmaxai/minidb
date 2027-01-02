/* Vector index method `ivf` (area vector_index): an inverted file of
 * clusters over one VECTOR column, searched exactly.
 *
 * Build: k-means (about √n clusters, a few Lloyd rounds on a sample) over
 * the vectors (unit-normalized for cosine, where the distance is a
 * monotone function of the L2 distance of unit vectors); every row goes
 * to its nearest centroid; each list knows its radius (the largest
 * distance of a member to the centroid).
 *
 * Search: lists in order of the lower bound d(q, c) − radius (triangle
 * inequality); members are tested with the caller's filter, their exact
 * distances (the SQL functions' values) kept in a top-k heap; the scan
 * stops when the next bound exceeds the k-th distance. The candidates
 * are every scanned row within the k-th distance (ties included), so the
 * answer is the flat scan's.
 *
 * Upkeep: entries are keyed by rowid (table rows are in rowid order) and
 * hold the Row pointer seen; when Table.version changes, a merge walk
 * places new rows, re-places changed ones and drops missing ones.
 *
 * Ownership: an Ivf is malloc'd and owned by the table's CacheSet
 * (cacheset.h; vindex.c puts it there); candidate arrays are in the
 * caller's arena. Threads may search one index at once when it is in sync
 * with the table; the rest needs the set's build lock. */
#ifndef MINIDB_IVF_H
#define MINIDB_IVF_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "arena.h"
#include "catalog.h"

typedef struct Ivf Ivf;

/* Builds an index over column col of t (cosine unless l2); nlist 0 =
 * automatic; codes: with the rows' short codes (method ivf_est). NULL if
 * the column has no usable vector. */
Ivf *ivf_build(const Table *t, int col, bool l2, int nlist, bool codes);
void ivf_free(Ivf *ix);
struct CacheSet;
/* The cache set that holds ix (cacheset.h). */
void ivf_in_set(Ivf *ix, struct CacheSet *cs);

/* The rows it has, and had when its lists were made (k-means). */
size_t ivf_rows(const Ivf *ix);
size_t ivf_made_rows(const Ivf *ix);
/* Brings ix up to date with t's rows (cheap when t did not change). */
void ivf_sync(Ivf *ix, const Table *t, int col);
bool ivf_in_sync(const Ivf *ix, const Table *t);

/* Row filter for a search: true if the row at position pos is kept;
 * *err set (and false) to abandon the search. */
typedef bool (*IvfKeep)(void *ud, uint32_t pos, bool *err);

typedef struct IvfStats {
    size_t lists, lists_scanned, rows_tested;
    size_t none, nzero; /* rows without a distance (their vector is NULL, or zero for cosine), which no search
                           finds; those that are not NULL */
    int nprobe;      /* ivf_probe: lists it was allowed (0 = exact) */
    double miss;     /* ivf_est: the rows of the k nearest it may expect to have missed (0 = exact) */
} IvfStats;

/* How exact a search is. */
enum { IVF_LOOKS = 48 };

typedef struct IvfMode {
    int nprobe;   /* > 0 (method ivf_probe): lists in order of their centroids' distance, at most nprobe of them
                     (more while a filter has kept fewer than k rows) */
    double miss;  /* > 0 (method ivf_est): stop when the lists not read hold no more than this share of the k
                     nearest rows, as far as can be told (ivf_est.c) */
    double share; /* of the rows that pass keep, about (1: no filter) */
    const struct ColTests *tests; /* ivf_est: the filter's `column op number` terms (colcache.h; NULL: none), so
                     that most rows it rejects are never looked at; keep decides about the others, unless they
                     are all of it */
    int rank;     /* > 0 (method ivf_rank, with miss): the lists as ivf_est, but exact distances only for the rank
                     rows of the best estimates by the short codes (ivf_walk.c rank_walk) */
    bool first;   /* with miss: an exact search of the lists first, if it need not read many rows (ivf_search.c) */
    int most;     /* > 0 (exact): false if it has to read more rows than so many lists hold (with look: true as soon as
                     it is known not to, without the rows) */
    float slack;  /* ivf_rank: the codes' error bounds are trusted times this (ivf_rank_slack; 0: 1) */
    bool range;   /* not the k nearest (k 1, no keep) but every row at most `within` away, exactly */
    bool look;    /* … no, only how many rows that would read (IvfStats.rows_tested), and up to IVF_LOOKS of them */
    double within;
} IvfMode;

/* The positions (ascending) of every kept row whose distance to q is at
 * most the k-th smallest among kept rows (ties included); rows without a
 * distance are for the caller to see to (IvfStats.none, ivf_none). False
 * when the index cannot answer exactly (rows with wrong-sized or huge
 * vectors exist, a filter error): the caller scans instead. */
/* vq (may be NULL): int8 bounds of the table's rows (vcache.h); a member
 * whose lower bound exceeds the current k-th distance is skipped without
 * reading its row. */
/* mode NULL: exact; else the answer is the best of the rows read. */
/* Whether a search of this mode stops by estimates (it does not use vq). */
bool ivf_estimates(const Ivf *ix, const IvfMode *mode);
struct VcQuery;
bool ivf_search(Ivf *ix, const Table *t, int col, const float *q, uint32_t dims, size_t k, IvfKeep keep, void *ud,
                Arena *a, uint32_t **pos, size_t *n, IvfStats *st, const struct VcQuery *vq, const IvfMode *mode);

/* The positions (ascending) of the rows without a distance, or (zeros) of
 * those of them that are not NULL. */
uint32_t *ivf_none(const Ivf *ix, int col, bool zeros, Arena *a, size_t *n);

/* Method ivf_probe: measures, on rows of t used as queries, which share of
 * their nearest neighbours (at depths 10, 100, 1000) the nearest p lists
 * hold, for p = 1, 2, ... (ivf_calib.c). Called at build and again when
 * the table has changed by a quarter since. */
void ivf_calibrate(Ivf *ix, const Table *t, int col);
/* The lists a search for k rows at recall target r must probe when about
 * sel of the rows pass its filter (1 = none); 0 = search exactly (target
 * 1, too deep, or no calibration). Calibrates first if due. */
int ivf_nprobe(Ivf *ix, const Table *t, int col, double target, size_t k, double sel);
/* Method ivf_est: IvfMode.miss for a recall target. With a margin, as
 * queries unlike the rows are harder to judge: questions to 76,000 text
 * passages then reach about the target, passages themselves more. */
static inline double ivf_est_miss(double recall) { return recall < 1 ? (1 - recall) / 6 : 0; }
/* Method ivf_rank: IvfMode.slack for a recall target, measured on rows of
 * t used as queries when not done yet for about as many rows (ivf_rank.c;
 * the est statistics must be ready). */
float ivf_rank_slack(Ivf *ix, const Table *t, int col, double target, size_t k, int rank, double miss);
/* … measured for n targets at once (their ranks and misses), the sample
 * queries' exact answers found once for all. */
/* The most rows that an exact search may be asked for without reading more
 * than IVF_FIRST_LISTS lists' worth of rows, for nearly all queries (0: not
 * even a few): measured on rows of the table used as queries, kept with ix
 * until the table has grown or shrunk by a quarter. A search for k rows with
 * a filter that keeps the share s goes as deep as one for k / s rows. */
enum { IVF_FIRST_LISTS = 10 };
size_t ivf_first_depth(Ivf *ix, const Table *t, int col);
void ivf_rank_calibrate(Ivf *ix, const Table *t, int col, size_t k, const double *targets, const int *ranks,
                        const double *misses, int n);
/* Measures what its searches need, if that was not done
 * for about as many rows as ix has now. Until then they are exact. */
void ivf_est_ready(Ivf *ix, int col);

/* Measuring ahead (vindex_measure, when no input comes) can be ended: while
 * a stop is set, the loops that make the estimate's numbers and ivf_rank's
 * slacks ask it now and then; once it has said true they end, and what
 * they made is thrown away (the next call measures again). Set and taken
 * back by the one thread that measures ahead; with none set nothing is
 * asked. */
void ivf_stop_set(bool (*stop)(void *), void *ud);
bool ivf_stop_asked(void);
/* Whether the estimate's numbers and ivf_rank's slacks may be measured
 * ahead now on ix, a load's lists that no index has and that are in sync
 * with t: only where the lists have no numbers yet (or those measured
 * ahead for t as it is now, maybe not all of them: a stop came) and no
 * slot is dead (measuring moves nothing then). Numbers measured ahead for
 * the table as it was are thrown away first. True: what is measured from
 * now on is marked as measured ahead for t as it is now. */
bool ivf_ahead_begin(Ivf *ix, const Table *t);
/* An index takes the lists ix: numbers measured ahead stay only if it
 * would measure the same ones at once (same: an ivf_rank index) and t is
 * as it was when they were measured; else they are thrown away, and ix is
 * as if nothing had been measured ahead. */
void ivf_ahead_settle(Ivf *ix, const Table *t, bool same);

#endif
