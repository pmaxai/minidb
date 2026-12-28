/* The best chunk of each document, joined with the documents:
 *
 *   SELECT d.title, r.dist FROM (SELECT …, row_number() OVER (PARTITION BY doc
 *   ORDER BY dist) AS rn FROM chunks) r JOIN docs d ON d.id = r.doc
 *   WHERE rn = 1 AND … ORDER BY r.dist LIMIT 10
 *
 * The subquery gives its first rows only (Select.rn_lead), more than the
 * query wants: the rows it left out come after all of these. Where the join
 * and the other conditions keep too few of them, the query runs again with all. */
#ifndef MINIDB_GUESS_H
#define MINIDB_GUESS_H

#include "exec_int.h"

/* Runs s, whose FROM is open and whose s->guess has such a limit; as
 * select_on (select_int.h). */
bool guess_run(Db *db, Select *s, SourceList *sl, RowSink *sink, EvalCtx *ctx);

#endif
