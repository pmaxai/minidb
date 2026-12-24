/* Loading the dump of an SQLite database: see restore.c. */
#ifndef MINIDB_RESTORE_H
#define MINIDB_RESTORE_H

#include "exec_int.h"

/* CREATE TABLE of an inner table of an fts5 table, which is not made here:
 * false if c is another one, else *ok. */
bool restore_create(Db *db, const CreateTable *c, Output *out, DbError *err, bool *ok);
/* An INSERT that only a dump has: false if st is another one, else *ok. */
bool restore_insert(Db *db, Stmt *st, Output *out, DbError *err, bool *ok);
/* PRAGMA writable_schema = OFF. */
bool restore_end(Db *db, DbError *err);

#endif
