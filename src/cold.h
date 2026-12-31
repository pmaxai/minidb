/* Reading a few rows of a table that is still in the file.
 *
 * A table's rows are read into memory when a statement first needs them
 * all (store_ready). For a query that needs only some, that would be the
 * whole file for a page or two, so a large table that was not read yet
 * enters FROM as a stand-in: the same columns and indexes, no rows
 * (Table.origin is the table itself). When WHERE is bound and the scan
 * starts (scan_narrow), cold_fill either finds which rows can matter,
 *  - by rowid: `id = 5`, `id IN (…)`, `id BETWEEN … AND …`, `id > 5`,
 *  - by an indexed column (`=`, IN, ranges), from the index stored in the
 *    file (colidx_file.h),
 *  - the first or last ones: LIMIT without WHERE, in rowid order or that
 *    of an indexed column,
 *  - `ORDER BY vec_distance_…(v, q) LIMIT k`: by the vector index stored in
 *    the file (vec_cold.c),
 *  - in a join, `b.id = a.x` (an indexed column of b too) once the few rows of a that matter are known,
 * and puts these into the stand-in; the query then runs on it as on a
 * small table (WHERE is tested again, so a few rows too many do not
 * matter). Or, the first time and whenever the table would not fit into
 * memory, it lets all rows pass through the stand-in, block by block
 * (Table.stream, if the query allows it: Scan.can_stream). Or it reads the
 * whole table after all and puts it into the place of the stand-in.
 *
 * A table is read whole once the lookups so far cost about as much as
 * that would have (cold_charge).
 *
 * Ownership: stand-ins belong to the Db and are used again by later
 * statements; their rows go when the statement ends (cold_end), those of a
 * subquery after each run of it (cold_release). */
#ifndef MINIDB_COLD_H
#define MINIDB_COLD_H

#include "exec_int.h"

/* The stand-in for t, NULL if t is to be used itself (db_table). */
Table *cold_source(Db *db, Table *t);
/* Fills the stand-ins among sc's sources, or replaces them by their
 * tables; false with ctx->err set when the file cannot be read. */
enum { COLD_BEST = 2 }; /* Table.cold_work of an fts5 table's stand-in that has only the best rows of a MATCH */
bool cold_fill(Scan *sc, const Expr *where);
/* Is there an index in the file with the order that the scan of a table wants (order_by, …), where the first rows it wants
 * and all with the last one's value, or so many times as many, are too many to be read one by one? */
bool cold_order_wide(Scan *sc, const Table *t, int64_t values);
/* How many rows of its one table in the file pass WHERE, if an index there
 * tells it without a look at them (before scan_narrow); -1: not so. */
int64_t cold_counted(Scan *sc, const Expr *where);
/* No subquery in e (nor anything else that could read a table). */
bool cold_plain(const Expr *e);
/* The stand-ins of sc's tables are empty again, also those that rows pass
 * through block by block: another scan of them wants other rows, or all once
 * more (no row of theirs is used any more). */
void cold_unfill(Scan *sc);
/* cold_near.c: the stand-in src->t gets all rows that where, on this table
 * alone, lets pass, as it bounds a distance (and others). want > 0: the first
 * so many of them would do. */
bool cold_near(EvalCtx *ctx, const Source *src, const FromItem *item, const Expr *where, int64_t want);
/* About which share of the rows of a table in the file, whose stand-in is to,
 * passes own, terms on that table alone, as some rows from all over it say. */
double cold_share(const EvalCtx *outside, const Table *to, const Expr *own);
/* About to spend on cold table t what reading this many of its rows in
 * passing costs (looking one up counts for up to 20): false when reading
 * it whole is the better deal by now. */
/* Room for n lookups in the table of the stand-in to: what a pass before them is
 * for (it may have used up what the table may cost before it is read whole). */
void cold_allow(Db *db, const Table *to, uint64_t n);
bool cold_charge(Table *t, uint64_t rows);
/* Table.stream: the next rows of the one source, in place of the last
 * ones; false at the end, or with *ok = false on an error. */
bool cold_next(Scan *sc, bool *ok);
/* The rows that pass through the stand-in come in the order of their rowids. */
bool cold_stream_by_rowid(const Table *to);
/* A scan of stand-in `to` begins: if all its rows have passed by for one
 * before, it is filled anew (they were not kept). */
void cold_stream_anew(Table *to);
/* So many rows this one stands for (Scan.counted). */
size_t cold_stream_alike(const Table *to, int64_t rowid);
/* Is a pass through t, whose rows are not kept, cheaper than reading it into memory? */
bool cold_stream_pays(Db *db, const Table *t);
/* The stand-in to has rows for all runs of sub: told if they go before the statement ends. */
void cold_hold_for(Db *db, const Table *to, Select *sub);
/* A query has run: no other thread reads for the stand-ins taken since then any more (a change may follow, and
 * what they read from goes). The rows that are there stay. */
void cold_rest(Db *db, uint64_t since);
/* A subquery has run: the stand-ins taken since Db.cold_uses was `since`
 * are free again (but for fts5 tables). No value may point into them. */
void cold_release(Db *db, uint64_t since);
/* A statement inside another ends (trigger.h Nest): all taken since then;
 * the outer one's rows may still be read. */
void cold_nest_end(Db *db, uint64_t since);
void cold_end(Db *db);
void cold_free(Db *db);

#endif
