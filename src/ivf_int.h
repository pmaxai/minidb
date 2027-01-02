/* Internals shared by ivf.c (kernels, k-means build, assignment,
 * upkeep) and ivf_search.c (the exact clustered search): the index
 * layout and the kernels both use. */
#ifndef MINIDB_IVF_INT_H
#define MINIDB_IVF_INT_H

#include "ivf.h"

#include "blob.h"
#include "cacheset.h"
#include "ivf_bits.h"
#include "rowslots.h"
#include "vcache.h"

#include <math.h>
#include <stdbool.h>
#include <stdint.h>

/* What is known of a row, by its slot (Ivf.slots). */
typedef struct IvfEntry {
    int64_t rowid;
    Row *row;        /* NULL: the slot is dead */
    uint32_t list;   /* UINT32_MAX: none, as it has no usable vector (or is dead) */
    float r;         /* distance to its list's centroid */
} IvfEntry;

/* Members sorted by their distance to the centroid: a query at distance
 * D from the centroid can only be within K of members with r in
 * [D − K, D + K] (triangle inequality), found by binary search. */
/* A member's numbers for its int8 bound (vcache_row, without the codes).
 * Method centred of area list_codes (ivf_lists.c), in a list with clen > 0:
 * what the codes miss is split along the list's centroid and across it; t is
 * the part along (with its sign, within ivf_centre_slack), err no less than
 * the length of the part across (INFINITY: not known, the row gets its exact
 * distance). */
typedef struct CopyRow {
    float inv, err;
    int32_t csum;
    float t; /* (where the compiler left a gap) */
    double norm2;
} CopyRow;

typedef struct IvfList {
    uint32_t *ent;   /* entry indices */
    float *r;        /* their distances to the centroid, ascending */
    uint32_t n, cap;
    double radius;   /* largest member distance to the centroid */
    float r2;        /* mean of r² */
    /* the members' int8 codes (and numbers) from the column's copy, in
     * member order: a query's bound loop reads them in sequence instead
     * of one scattered row after another; cok false = stale (membership
     * or order changed), rebuilt when a query next reads the list */
    int8_t *cc;
    CopyRow *crow;
    double clen;     /* method centred: the centroid's length as the copies were made with (0: without a direction) */
    void *cc_mem;    /* its own memory for them (else they are in cc_block) */
    uint32_t ccap;
    bool cok;
    /* the members' short codes (ivf_bits.h) in member order, the first and
     * the second ones, each from a cache line's start; NULL: the index has
     * none. In bits_block, or bits_mem of its own */
    uint8_t *bits, *bits2;
    void *bits_mem;
    uint32_t bcap;
    /* the first codes by columns (ivf_bits.h bits_cols_make) for the scan by
     * tables, made when a search first wants them and again after the
     * members changed (colsok false: as cok) */
    uint8_t *cols;    /* (from a cache line's start, in cols_mem) */
    void *cols_mem;
    uint32_t colscap; /* rows there is room for */
    bool colsok;
} IvfList;

struct Ivf {
    uint32_t dims;
    bool l2;
    int nlist;
    float *cent;     /* nlist × dims (unit length for cosine) */
    float *cnorm;    /* |c|² per centroid */
    struct AmxMat *ctiles; /* placing rows: the centroids as tiles, made when first needed */
    float *cbias;    /* … with −|c|²/2 for L2 (ivf.c cent_tiles) */
    bool ctiles_made;
    /* the centroids' mean, and each one relative to it, with |rel|²: what
     * ivf_est reckons with. Distances are the same from there, and the
     * products of short vectors lose less in few bits (the embeddings of a
     * model often have much of their length in common) */
    float *from, *rel, *rnorm;
    /* search: the centroids in bf16 (rows of dpad, zero padded) and each
     * one's rounding error |c − bf16(c)| (rounded up); NULL without
     * AVX-512 BF16. Half the bytes of cent: the query's pass over all
     * centroids is bound by reading them (L3), and they now stay in L2 */
    uint16_t *cent16;
    float *cerr;
    /* … and in 8 bits (with AVX-512 VNNI): half the bytes again, each
     * one's rounding error |c − c̃| (rounded up) in cerr8; the exact search's
     * pass over all centroids uses these when there are both */
    struct IvfBytes *cent8;
    float *cerr8;
    float *cnr;      /* |c| per centroid, rounded up (with cerr: the exact search's error bounds) */
    uint32_t dpad;
    IvfList *lists;
    float *rad;      /* lists[c].radius rounded up to a float, side by side: the
                        exact search's pass over all lists (set with radius: ivf_raise) */
    float *half;     /* ivf_half of those (cosine) */
    bool flat;       /* ivf_flat of the centroids */
    /* coarse groups of centroids, to place rows quickly: a row goes to the
     * nearest centroid of its PROBE nearest groups (any list is correct:
     * the radii cover whatever lands in a list) */
    int ncoarse;
    float *coarse;   /* ncoarse × dims */
    uint32_t *gstart; /* group g's centroids: gmem[gstart[g] .. gstart[g + 1]) */
    uint32_t *gmem;
    float typ2;      /* a row's squared distance to its centroid on average, about (0: not known);
                        rows placed by the groups much farther than this are tried against every centroid */
    /* a level above the lists for searches (ivf_groups.c); NULL: none */
    struct IvfGroups *groups;
    RowSlots slots;  /* the rows (rowslots.h) */
    IvfEntry *ent;   /* by slot, slots.cap of them */
    uint64_t version; /* of the table the slots are up to date with */
    size_t made_rows; /* rows when the lists were made */
    VEC(uint32_t) none; /* the slots of the rows without a distance (NULL, zero for cosine), ascending; in no list */
    size_t nzero;    /* … of them not NULL */
    size_t nodd;     /* … or neither: a vector of another size or with values too large. No search then */
    CacheSet *cset;  /* the set it is in, whose build lock guards the lists'
                        code copies made on the way (NULL: none) */
    /* ivf_probe calibration (ivf_calib.c): curve[d * (cmax + 1) + p] = share
     * of the depth-d neighbours (d: 10, 100, 1000) in the nearest p lists */
    float *curve;
    int cmax;        /* probes measured (≤ nlist) */
    size_t cal_rows; /* table rows when calibrated (0 = never) */
    /* ivf_est: see "The estimate" below; NULL: not made (yet), or not to
     * be had (est_rows says for how many entries it was tried) */
    struct IvfEst *est;
    size_t est_rows;
    /* ivf_rank: slacks measured per target (ivf_rank.c) */
    struct IvfRankCal {
        double target;
        size_t k, rows;
        float slack;
        bool planes; /* measured with the scan by planes: the tables' estimates are closer (ivf_bits.h) */
    } rank_cal[4];
    int nrank_cal;
    /* how deep exact searches stay within a few lists (ivf_first_depth), measured when the table had first_rows rows
     * (0: not yet) */
    size_t first_rows, first_depth;
    /* est and rank_cal were measured ahead of an index, on a load's lists
     * (ivf_ahead_begin), for the table at ahead_version with ahead_rows
     * rows (as ivf_in_sync tells one state of a table from another): an
     * index that takes the lists keeps them only if it would measure the
     * same now (ivf_ahead_settle) */
    bool ahead;
    uint64_t ahead_version;
    size_t ahead_rows;
    size_t stride, stride2; /* bytes of a member's codes (0: no codes) */
    void *bits_block, *cc_block; /* the lists' codes as they were made at once */
    void *cols_block; /* … and their first codes by columns (IvfList.cols) */
};

/* Slot s (its entry's list is UINT32_MAX) comes to none, or leaves it. */
void ivf_none_add(Ivf *ix, int col, uint32_t s);
void ivf_none_drop(Ivf *ix, int col, uint32_t s);
/* The slots that are not in none, by number, to take samples from. */
static inline size_t ivf_some(const Ivf *ix) { return ix->slots.n - ix->none.len; }
uint32_t ivf_some_slot(const Ivf *ix, size_t i);

typedef struct IvfRankCal IvfRankCal;
enum { IVF_RANK_CALS = 4 };
enum { IVF_DEPTHS = 3 };
extern const size_t ivf_depths[IVF_DEPTHS];
/* The centroids' squared distances to the (normalized) query qn, as the
 * search orders lists (ivf_search.c). */
void ivf_center_d2(const Ivf *ix, const float *qn, Arena *a, double *d2);
/* Approximate search's candidate lists: those of the query's nearest
 * coarse groups, nearest centroid first (*lists, their squared distances
 * *d2s, in a); -1 when the index has too few groups (all lists then). */
int ivf_probe_lists(const Ivf *ix, const float *qn, Arena *a, int **lists, double **d2s);

/* A list on a search's way: */
typedef struct IvfOrder {
    double lb;       /* lower bound of its distances, in the metric */
    double dlo, dhi; /* the L2 distance of the query to the centroid is in [dlo, dhi] */
    int list;
} IvfOrder;
/* A row can only be within kth of the query (in the metric) if its
 * distance to a centroid differs from the query's (at most dhi) by no
 * more than this. The slack covers the rounding of the distances
 * compared: about 1e-8 absolute in a computed cosine distance, 1e-7 of
 * their size in the others. */
static inline double ivf_reach(bool l2, double kth, double dhi) {
    double d = l2 ? kth : sqrt(2 * (kth + 3e-8));
    return d * (1 + 2e-6) + 1e-6 * dhi + 1e-4;
}
/* Cosine: q, a centroid c and the rows x are of unit length, and the angle
 * between q and x is at least the one between q and c less that between c
 * and x, at most their sum. As distances, |q − c| = d and |c − x| = r (the
 * chords 2 sin(angle / 2)): |q − x| is not below ivf_less(d, r) nor above
 * ivf_more(d, r), which are nearer to one another than d − r and d + r. */
static inline double ivf_half(double d) { return d < 2 ? sqrt(1 - d * d / 4) : 0; } /* cos(angle / 2) */
static inline double ivf_less(double d, double r) { return d > r ? d * ivf_half(r) - r * ivf_half(d) : 0; }
static inline double ivf_more(double d, double r) { return d * d + r * r < 4 ? d * ivf_half(r) + r * ivf_half(d) : 2; }
/* Are not all centroids of unit length (cnorm: their squares), so that only
 * the bounds of flat space hold? */
static inline bool ivf_flat(bool l2, const float *cnorm, int n) {
    for (int c = 0; c < n && !l2; c++) l2 = !(fabsf(cnorm[c] - 1) < 1e-5f);
    return l2;
}
/* No row of a list with that radius is nearer than this to a query at least
 * dlo away from its centroid (an L2 distance of the vectors as the index sees them). */
static inline double ivf_least(bool flat, double dlo, double radius) {
    const double r = radius * (1 + 1e-6) + 1e-4;
    return !flat ? ivf_less(dlo, r) : dlo > r ? dlo - r : 0;
}
/* A row within kth of a query dlo to dhi away from its centroid is itself
 * *from to *to away from that. */
static inline void ivf_annulus(bool l2, bool flat, double kth, double dlo, double dhi, double *from, double *to) {
    const double d = ivf_reach(l2, kth, dhi);
    *from = flat ? dlo - d : ivf_less(dlo, d);
    *to = flat ? dhi + d : ivf_more(dhi, d);
}
/* The error of |q|² + |c|² − 2 q·c computed from f32 products. */
static inline double ivf_d2_error(double qq, double cc) { return 1e-6 * (qq + cc); }
/* Groups: a level above the lists (ivf_groups.c). Group k has a centre and
 * a radius: every row of each of its lists is within the radius of the
 * centre, as an L2 distance of the vectors as the index sees them. */
typedef struct IvfGroups IvfGroups;
/* Makes ix->groups from the centroids and the coarse groups (NULL: few
 * lists, nothing to gain, or MINIDB_IVF_GROUPS=0). */
void ivf_groups_make(Ivf *ix);
void ivf_groups_free(IvfGroups *g);
void ivf_groups_raised(Ivf *ix, uint32_t c); /* list c's radius was raised */
int ivf_groups_count(const IvfGroups *g);
/* MINIDB_IVF_GROUPS names a number of lists: groups whatever they save (tests on small indexes). */
bool ivf_groups_any_size(void);
/* Do searches gain by them? A search tells how many lists it scored besides
 * the groups; when most searches scored nearly all (queries or data that
 * the groups' bounds do not separate), the next ones go without (pay
 * false: it counts them). */
enum { IVF_GROUPS_EXACT, IVF_GROUPS_EST }; /* (judged apart: what one gains nothing by, the other may) */
bool ivf_groups_pay(IvfGroups *g, int kind);
void ivf_groups_used(IvfGroups *g, int kind, int nlist, long scored);
const uint32_t *ivf_groups_lists(const IvfGroups *g, int group, uint32_t *n);
double ivf_groups_radius(const IvfGroups *g, int group);
int ivf_groups_of(const IvfGroups *g, uint32_t list); /* list's group */
const float *ivf_groups_centre(const IvfGroups *g, int group); /* dims floats */
/* The squared L2 distances from the query qn (qq = |qn|²) to the groups'
 * centres as intervals (room for ivf_groups_count each). */
void ivf_groups_d2(const Ivf *ix, const float *qn, double qq, Arena *a, double *d2lo, double *d2hi);
/* This thread's next search goes without the groups (vindex.c: MINIDB_IVF_GROUPS=ab). */
extern _Thread_local bool ivf_groups_skip;
/* … takes its spread from the sample rows and their lists' means, not from
 * the rows relative to the means (vindex.c: MINIDB_IVF_SAMPLE=ab). */
extern _Thread_local bool ivf_sample_lists;
/* MINIDB_IVF_SAMPLE: 0 rel (the default), 1 lists (as before 2026-12-23), 2 ab (both made). */
int ivf_sample_mode(void);
/* Counts for MINIDB_VTIME: a search's products with groups' centres and with lists' centroids or means. */
extern _Thread_local long ivf_tree_groups, ivf_tree_lists;

/* List c's radius raised to r (never lowered), with its float copy. */
static inline void ivf_raise(Ivf *ix, uint32_t c, double r) {
    if (r <= ix->lists[c].radius) return;
    ix->lists[c].radius = r;
    float f = (float)r;
    ix->rad[c] = (double)f < r ? nextafterf(f, INFINITY) : f;
    ix->half[c] = (float)ivf_half(r) + 1e-6f;
    if (ix->groups) ivf_groups_raised(ix, c);
}
/* The estimate (method ivf_est, ivf_est.c): how many of the nearest rows
 * are likely to be in lists not read yet. A search reads the most
 * promising lists first and stops when that is below the share its recall
 * target allows. */
enum { IVF_TAIL = 384, IVF_EST_ROWS = 8192 /* fewer entries: exact */ };
typedef struct IvfEst IvfEst;
/* Makes ix->est from ix's entries (column col; the lists are filled). */
void ivf_est_make(Ivf *ix, int col);
void ivf_est_free(IvfEst *e);
/* In the file (ivf_est_file.c): with from, for searches, and at the end
 * what only its upkeep in memory needs. */
void ivf_est_put(const Ivf *ix, BlobOut *o);
size_t ivf_est_size(int nlist, uint32_t dims);
/* The point that the codes measure queries from (malloc'd; NULL: not to be read). */
float *ivf_est_from(Pager *p, PageNo root, uint64_t at, uint32_t dims);
/* NULL: damaged. *from: ix->from (malloc'd). whole: all of it. */
IvfEst *ivf_est_get(Pager *p, PageNo root, uint64_t at, int nlist, uint32_t dims, bool whole, float **from);

/* Is a squared distance D between rows less than what floats tell apart in
 * the distances to the lists? Then the statistics say nothing about which
 * list holds the nearest rows (some numbers are 1e6 and the rows a
 * thousandth of a millionth of that apart). q2: |q − from|²; from2: |from|². */
bool ivf_est_blurred(const IvfEst *e, double from2, double q2, double D);

/* Keep it up to date: after the entries todo[0 .. n) came into the lists,
 * and after anything changed in these (their r2 is right again). */
void ivf_est_added(Ivf *ix, int col, const uint32_t *todo, size_t n);
void ivf_est_lists(Ivf *ix);
/* What the estimate knows of ix->groups (ivf_est_groups.c), made again:
 * after either of the two was made. */
void ivf_est_groups(Ivf *ix);

/* n vectors in 8 bits (ivf_bytes.c); NULL on processors without the kernel
 * unless anyway is set. */
typedef struct IvfBytes IvfBytes;
IvfBytes *ivf_bytes_make(const float *x, int n, uint32_t dims, bool anyway);
void ivf_bytes_free(IvfBytes *b);
void ivf_bytes_set(IvfBytes *b, int i, const float *x); /* another vector i */
void ivf_bytes_copy(IvfBytes *to, int i, const IvfBytes *from, int j); /* vector i of to = vector j of from, as stored */
/* In the file (blob.h): so many bytes, written, and read from at on (NULL:
 * damaged). */
size_t ivf_bytes_size(int n, uint32_t dims);
void ivf_bytes_put(const IvfBytes *b, BlobOut *o);
IvfBytes *ivf_bytes_get(Pager *p, PageNo root, uint64_t at, int n, uint32_t dims);
/* The query in 8 bits (in a), value = (byte − 128) · *step. */
const uint8_t *ivf_bytes_query(const float *q, uint32_t dims, Arena *a, float *step);
/* out[i] ≈ q · vector i. */
void ivf_bytes_dots(const IvfBytes *b, const uint8_t *q, float step, Arena *a, float *out);
/* out[i] ≈ q · vector rows[i], for m of them: the numbers ivf_bytes_dots gives. */
void ivf_bytes_dots_at(const IvfBytes *b, const uint8_t *q, float step, const uint32_t *rows, int m, float *out);
/* |x − vector i as stored| (rounded up), for bounds. */
double ivf_bytes_err(const IvfBytes *b, int i, const float *x);
/* |q − q as ivf_bytes_query stored it| and |that|, rounded up. */
void ivf_bytes_query_err(const float *q, uint32_t dims, const uint8_t *q8, float step, double *err, double *norm);

/* One query's view of the lists (arrays by list, in the caller's arena). */
typedef struct IvfEstQuery {
    const IvfEst *e;
    int nlist;
    float *mid;   /* squared distance of the query to the mean of its rows */
    float *isd;   /* 1 / the standard deviation of its rows' around that */
    float *key;   /* how near its nearest rows are likely to be; +∞: read */
    float *left;  /* its rows that pass the filter, about; 0: read */
    int *near;    /* which tail counts for it */
    int *read, nread;
    float best;   /* key of the first list */
    double k, limit, share, miss;
    double kept;  /* another share, found out on the way (1) */
    const float *rows;
    struct EstTree *tree; /* with groups (ivf_est_groups.c): the lists of the groups not opened yet
                             stand as "read" above; NULL: every list has its numbers */
    const float *qc; /* the products with the means */
    uint64_t *live;  /* without groups, after ivf_est_beyond: the blocks of lists that have one left (a bit each) */
    double rows_all; /* … and the rows of all lists */
} IvfEstQuery;
/* q: the query relative to ix->from, qq = |q|². ix (may be NULL: no groups
 * above the lists) with the query qn as the index sees it, nn = |qn|². */
void ivf_est_begin(IvfEstQuery *s, const IvfEst *e, const float *q, double qq, size_t k, const IvfMode *mode, Arena *a,
                   const Ivf *ix, const float *qn, double nn);
/* The list to read next (it counts as read then), -1: there is none. */
int ivf_est_next(IvfEstQuery *s);
/* Whether the lists not read can be left out, when the k-th nearest row so
 * far is at the squared distance D. */
bool ivf_est_enough(IvfEstQuery *s, double D);
/* Counts as read the lists none of whose rows is within D, as the angles
 * between the query (qf: its product with ix->from), a list's mean and its
 * farthest row say, whatever the statistics expect. Cosine, without groups. */
void ivf_est_beyond(IvfEstQuery *s, const Ivf *ix, double qf, double D, Arena *a);
/* How many of the errors they state to allow the estimates from the first
 * short code and (*second) from both. */
double ivf_est_errors(const IvfEstQuery *s, double *second);
/* About how many rows the whole search has to read (D: the k-th nearest
 * is within that, squared; INFINITY: not known). */
size_t ivf_est_rows(IvfEstQuery *s, double D);
int ivf_argmin(const float *v, int n);

void ivf_ord_heapify(IvfOrder *h, int n); /* min-heap on lb */
IvfOrder ivf_ord_pop(IvfOrder *h, int *n);
void ivf_heap_down(double *h, size_t n, size_t i); /* max-heap */
/* The k smallest distances so far (a max-heap: h[0] is the k-th once hn
 * == k) and every row that was not farther than h[0] when tested. */
typedef struct IvfCand {
    double d;
    uint32_t pos;
} IvfCand;
typedef struct IvfTop {
    double *h;
    size_t hn, k;
    IvfCand *cand;
    size_t nc, cap;
    Arena *a;
    bool fixed; /* h[0] stays as it is (IvfMode.range) */
} IvfTop;
void ivf_top_init(IvfTop *t, size_t k, Arena *a);
void ivf_top_add(IvfTop *t, double d, uint32_t pos);
/* The distance of e's row to the query q as the SQL function gives it;
 * false: it has none. */
bool ivf_exact(const Ivf *ix, const IvfEntry *e, int col, const float *q, double *d);

/* The search of method ivf_est below recall 1 (ivf_walk.c): qn = q as the
 * index sees it, qq = |qn|². False: a scan is the better way, or keep
 * failed. */
bool ivf_est_walk(const Ivf *ix, int col, const float *q, const float *qn, double qq, IvfKeep keep, void *ud,
                  const IvfMode *mode, IvfTop *top, IvfStats *st);

/* x −= y. */
static inline void ivf_minus(float *x, const float *y, uint32_t dims) {
    for (uint32_t i = 0; i < dims; i++) x[i] -= y[i];
}
/* The query as the index sees it (unit length for cosine); false: zero. */
bool ivf_query(bool l2, const float *q, uint32_t dims, float *qn);
/* ivf_sync.c: the entries for t's rows, none of them in a list yet; */
void ivf_entries(Ivf *ix, const Table *t);
/* no dead slots: every row's slot is its position. */
void ivf_pack(Ivf *ix);

/* An index with these centroids (copied) and empty lists, no entries. */
Ivf *ivf_shell(uint32_t dims, bool l2, int nlist, const float *cent);
/* Finds the nearest list of the entries todo[0 .. n) (their list and r) and
 * widens its radius; codes (may be NULL): room for their short codes. */
void ivf_assign(Ivf *ix, const Table *t, int col, const uint32_t *todo, size_t n, uint8_t *codes);
/* Puts the entries todo[0 .. n) into their nearest lists and makes the
 * lists from all entries' list numbers. */
void ivf_place(Ivf *ix, const Table *t, int col, const uint32_t *todo, size_t n, const VCache *vc);

/* ivf_lists.c: all lists from the entries' list numbers, with the short
 * codes if stride is set (codes: those of all entries, or NULL: made from
 * the rows) and copies of the int8 codes (vc, may be NULL). */
void ivf_lists_make(Ivf *ix, int col, const uint8_t *codes, const VCache *vc);
/* Members renumbered (map: old slot -> new one, UINT32_MAX: gone). */
void ivf_lists_keep(Ivf *ix, const uint32_t *map);
/* Entry e out of its list. */
void ivf_list_drop(Ivf *ix, uint32_t e);
/* The entries todo[0 .. n) into their lists; codes: theirs, in this order. */
void ivf_lists_add(Ivf *ix, int col, const uint32_t *todo, size_t n, const uint8_t *codes);
void ivf_lists_free(Ivf *ix);

void ivf_pick(void); /* chooses the kernels (once) */
/* f32 dot product (chosen by the processor; set when an index is built). */
extern float (*ivf_dotf)(const float *, const float *, uint32_t);
void ivf_dot4(const float *x, const float *const c[4], uint32_t n, float out[4]);
/* out[i] = x · row i of the n rows (of dims floats each) at m; out has
 * room for n rounded up to 4. */
void ivf_dots(const float *x, const float *m, uint32_t dims, int n, float *out);
/* The query's products with all centroids into qc (room for nlist + 4);
 * returns it in bf16 if that was used (NULL: f32), with its rounding
 * error and norm in *err and *norm (may be NULL). */
const uint16_t *ivf_center_dots(const Ivf *ix, const float *qn, Arena *a, float *qc, double *err, double *norm);
/* The exact search's pass: as ivf_center_dots, in 8 bits when the index has
 * them; *cerr: each centroid's rounding error for the bounds (NULL: the f32
 * products, exact up to their rounding). */
void ivf_center_bounds(const Ivf *ix, const float *qn, Arena *a, float *qc, double *err, double *norm, const float **cerr);
/* The row's vector as the index sees it (unit length for cosine) in out;
 * false if it has none usable. */
bool ivf_row_vec(const Row *r, int col, uint32_t dims, bool l2, float *out);
/* (l2) From this square of its length on, a vector is one the index's
 * floats have no room for: IvfIndex.nodd, no search then. */
#define IVF_LARGE 1e36f
uint32_t ivf_nearest(const Ivf *ix, const float *x, const float *cnorm);
void ivf_bf16_row(const float *x, uint32_t n, uint32_t pad, uint16_t *out, double *err, double *norm);
void ivf_dots_bf16(const uint16_t *q, const uint16_t *C, uint32_t pad, int n, float *out);
void ivf_list_copy(const Ivf *ix, IvfList *L, const VCache *vc);
/* About how long a filtered search takes (ivf_walk.c): for so many members of
 * lists; for all rows that pass. */
double ivf_lists_ns(const Ivf *ix, const IvfMode *mode, double rows);
double ivf_scan_ns(const Ivf *ix, const IvfMode *mode);
/* Method centred: how far CopyRow.t may be from what it stands for, in a
 * list whose members are within radius of a centroid of length len. */
double ivf_centre_slack(double radius, double len);
/* A member's CopyRow.t (*along) and err (*across) from its distance r to the
 * centroid c (of length len > 0), its int8 codes (times inv: the vector,
 * about) and err, the length of what these miss (rounded up). */
void ivf_centre_row(double r, const int8_t *restrict codes, double inv, double err, const float *restrict c, double len,
                    uint32_t d, float *along, float *across);
/* What a search needs of a list for such rows (ivf_lists.c). */
void ivf_centre_query(const float *c, double len, double radius, const float *qn, double qq, uint32_t dims, double *along,
                      double *across, double *slack);
/* Area list_codes (MINIDB_LIST_CODES): 0 int8, 1 centred: the lists' copies
 * are made with CopyRow.t and searches use it; 2 ab: made so, and every
 * other search of a thread bounds as int8 does (vindex.c, with MINIDB_VTIME). */
int ivf_centred_mode(void);
/* This thread's next search bounds its rows as method int8 (vindex.c). */
extern _Thread_local bool ivf_centred_plain;
/* The length of a centroid as method centred takes it (kept with the copies:
 * IvfList.clen); 0: it has no direction. */
double ivf_centre_len(const float *c, uint32_t dims);
/* L->cols from L->bits (the caller holds the build lock of ix's cache set, if it is in one). */
void ivf_list_cols(const Ivf *ix, IvfList *L);
/* This thread's next search scans the first codes by planes, not by tables (vindex.c: MINIDB_IVF_SCAN=ab). */
extern _Thread_local bool ivf_scan_planes;
/* Whether this thread's searches of ix now scan the first codes by tables (ivf_walk.c). */
bool ivf_by_tables(const Ivf *ix);
/* MINIDB_IVF_SCAN: 0 tables where the processor has the kernel (the default
 * where that is faster: bits_cols_faster), 1 planes, 2 ab. */
int ivf_scan_mode(void);

#endif
