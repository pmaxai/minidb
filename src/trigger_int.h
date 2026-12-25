/* What the files of triggers share (trigger.h explains the whole): trigger.c
 * has the programs and runs them, trigger_rows.c and trigger_view.c the
 * statements on tables and on views that start them, trigger_names.c looks
 * at what they name, trigger_ddl.c makes and drops them. */
#ifndef MINIDB_TRIGGER_INT_H
#define MINIDB_TRIGGER_INT_H

#include "trigger.h"

/* What NEW or OLD stands for: a row of t. */
TrigRow trig_row(Db *db, const Table *t, const Value *vals, Value rowid);
/* The triggers of one time for one row. *skip: RAISE(IGNORE), the row is
 * left as it is. */
bool trig_fire(Db *db, const TrigSet *s, TrigTime time, const TrigRow *nw, const TrigRow *old, OnConflict oc, bool *skip, DbError *err);
/* A statement that changes row after row: all or nothing, but for OR FAIL
 * (one inside others goes with the outermost). */
void trig_start(Db *db);
bool trig_finish(Db *db, bool ok, long long changes, Output *out, DbError *err);

#endif
