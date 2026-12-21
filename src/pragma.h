/* Settings of the run (SPEC stage 11): the vector search recall target.
 * Process-wide, not stored in the database file. */
#ifndef MINIDB_PRAGMA_H
#define MINIDB_PRAGMA_H

#include <stdbool.h>

/* The recall target r, 0.5 ≤ r ≤ 1 (1 = exact): MINIDB_VECTOR_RECALL at
 * start, else 0.95, until PRAGMA vector_recall = r changes it. */
double vector_recall(void);
void vector_recall_set(double r);
/* r as the plan and PRAGMA show it ("0.95", "1 (exact)"), into buf. */
const char *vector_recall_text(char *buf, int len);

struct PragmaStmt;
/* PRAGMA integrity_check (needs the file; the others do not). */
bool pragma_is_check(const struct PragmaStmt *pr);

#endif
