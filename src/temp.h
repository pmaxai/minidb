/* TEMP tables, views and triggers: one session's own, never in the file.
 *
 * They are tables of the catalog like others (Table.temp), so that
 * transactions and savepoints carry them, but whoever shares or writes a
 * catalog leaves them out (hub_share_tables, store_write.c, the vector
 * indexes: VecIndex.temp), and whoever brings a session to another state
 * of the file or another branch moves them along (temps_move). Stored and
 * TEMP tables have one name space here: a stored table that another session
 * makes takes the name over, and the TEMP one goes.
 *
 * A TEMP trigger on a TEMP table is one of the table's (Table.triggers). On
 * a stored table it may not be: sessions share those. It is kept by a hidden
 * TEMP table, TEMP_TRIGGERS, and says which table it is on (Trigger.on).
 *
 * What changes nothing but TEMP objects (temp_only) needs neither the write
 * lock nor a commit. */
#ifndef MINIDB_TEMP_H
#define MINIDB_TEMP_H

#include "exec_int.h"

#define TEMP_TRIGGERS HIDDEN_NAME "temp_triggers"

/* The TEMP tables of `from`, and the vector indexes on them, go into `to`,
 * but for those whose name is taken there: they stay behind. */
void temps_move(Catalog *from, HashMap *vfrom, Catalog *to, HashMap *vto);

/* Does st, which writes, change TEMP objects alone? */
bool temp_only(Db *db, const Stmt *st);

/* The table (hidden, or TEMP itself) that keeps the triggers which the
 * session alone has on t: made for t if need be. */
Table *temp_triggers_for(Db *db, Table *t);
/* The TEMP triggers on stored tables, or NULL. */
const Table *temp_triggers(Db *db);
/* Does anything start when a row of t changes, t's own triggers or the
 * session's? */
bool has_triggers(Db *db, const Table *t);
/* t is gone, and its TEMP triggers with it. */
void temp_triggers_drop(Db *db, const char *table);

#endif
