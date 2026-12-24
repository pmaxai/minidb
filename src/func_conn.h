/* Connection functions (func_conn.c): last_insert_rowid() and others. */
#ifndef MINIDB_FUNC_CONN_H
#define MINIDB_FUNC_CONN_H

#include <stddef.h>

#include "functions.h"

extern const FuncDef conn_functions[];
extern const size_t n_conn_functions;
/* PRAGMA compile_options: the i-th, NULL after the last. */
const char *compile_option(size_t i);

#endif
