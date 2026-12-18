/* Method registry (SPEC "Alternatives"): every area with several methods
 * lists them here; MINIDB_<AREA> in the environment picks the default.
 *
 * Ownership: names are static strings; methods_table() returns a new
 * Table the caller frees with table_free. */
#ifndef MINIDB_METHODS_H
#define MINIDB_METHODS_H

#include "catalog.h"

/* The method used when a statement names none (env override first). */
const char *default_method(const char *area);
/* The registered (static) name matching `name` case-insensitively, or NULL. */
const char *method_find(const char *area, const char *name);
/* Rows of the minidb_methods system table. */
Table *methods_table(void);

#endif
