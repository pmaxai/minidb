/* Which results of a subquery or view nobody reads: they are not worked out
 * (SQLite has NULL for them, too). On the syntax tree, before it runs. */
#ifndef MINIDB_UNREAD_H
#define MINIDB_UNREAD_H

#include "select_int.h"

/* sub is what item it of the query that ctx runs reads (names: what its
 * columns are called, NULL: as sub says). Sets Select.unread of sub, or of
 * each core of it. sees: as push_into. */
void unread_note(const EvalCtx *ctx, const FromItem *it, Select *sub, const char *const *names, int nnames, size_t sees);
/* Does the query that ctx runs read none of sub's columns, but only how many rows there are? */
bool unread_all(const EvalCtx *ctx, const FromItem *it, const Select *sub, const char *const *names, int nnames, size_t sees);
/* … does so for the results of s, bound; Select.unread is set. False: an
 * error in one of them. */
bool unread_drop(const Select *s, EvalCtx *ctx, ReadySelect *r);
/* Does s need all its columns (groups, DISTINCT, …)? */
bool select_needs_all(const Select *s);

#endif
