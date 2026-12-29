/* Shared by what finds near rows: vecscan.c (ORDER BY a distance LIMIT k)
 * and vecnear.c (distances under a number). */
#ifndef MINIDB_VECSCAN_H
#define MINIDB_VECSCAN_H

#include "exec_int.h"

typedef struct VScored {
    double d;
    uint32_t r;
} VScored;
/* out[i] = distance of row pos[i] (negated for DESC; NAN: it is NULL, then
 * *none); false if a vector cannot be compared. Large inputs are split over
 * threads. */
bool vec_distances(const Table *t, int col, int metric, bool desc, Value q, const uint32_t *pos, size_t m, VScored *out, bool *none);
/* Evaluates e without reporting an error (false then). */
bool eval_silent(EvalCtx *ctx, const Expr *e, Value *v);
/* w without its AND terms that hold a distance to q, or a score of it,
 * under a number (w itself if there are none, NULL if nothing else is left). */
const Expr *without_caps(EvalCtx *ctx, const Source *src, const Expr *w, int metric, int col, Value q);
/* The distance that a term of where bounds from above, on source src alone;
 * *below: no row whose distance is larger passes. NULL: there is none. */
const Expr *cap_term(EvalCtx *ctx, const Source *src, const Expr *where, double *below);

/* A search is about to read m vectors of t's column col from the rows: is it
 * time for the int8 copy (of a smaller table: a larger one has it at once)? */
bool vec_copy_pays(Table *t, int col, size_t m);
/* Leaves of rows[0 .. *n) of src those near enough for one of a subquery's
 * conditions rest, `distance < number` (vecnear.c). False: there is no such
 * condition, or it is not known (rows are as they were). */
bool near_some(EvalCtx *ctx, const Source *src, Expr *const *rest, int nrest, uint32_t *rows, size_t *n);
/* Is `distance < number` a term of the AND chain w? */
bool near_capped(EvalCtx *ctx, const Source *src, const Expr *w);
/* … by whose vector index or clusters the rows under it are found? */
bool near_indexed(EvalCtx *ctx, const Source *src, const Expr *w);
/* … what that takes, ns (INFINITY: it is not possible); *found: at most so many rows (or fewer). */
double near_search_ns(EvalCtx *ctx, const Source *src, const Expr *w, double *found);
/* From so many rows on the vectors' clusters find the near ones of them sooner than a look at each does. */
size_t clusters_from(size_t n);
/* Will the rows wanted (Scan.enough, first_rows) be found by testing row after
 * row of the n in ix (NULL: those from `from` on) before a look at the vectors
 * of all these could be done? A few are tried. */
/* So many of the scan's rows that come first are wanted (0: all, or those that an order asks for). */
int64_t scan_wanted(const Scan *sc);
bool near_found_soon(Scan *sc, const Expr *where, const uint32_t *ix, size_t from, size_t n);
/* One more search among all of the column's vectors: for the MANYth of a
 * statement, a correlated subquery's or a join's, they are clustered. */
void vec_searches(Table *t, int col, int metric);

/* A join level whose rows are near a vector of the levels before it: … ON
 * vec_distance_cosine(a.emb, b.emb) < 0.2 (access.c LP_NEAR). */
struct NearLevel *near_level_find(Scan *sc, int k, const Expr *where);
/* Could the condition w be that of level k? The tables its vector is of (0:
 * no). */
uint32_t near_level_needs(const Scan *sc, int k, const Expr *w);
/* The level starts anew: the positions (ascending) of the rows, of the nsome
 * in some (NULL: all), that can satisfy the condition, valid until the next
 * call. False: not known. */
bool near_level_rows(Scan *sc, int k, struct NearLevel *nl, const uint32_t *some, size_t nsome, const uint32_t **list, size_t *n);
void near_level_note(const Scan *sc, int k, const struct NearLevel *nl, const char *before);

#endif
