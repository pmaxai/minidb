#include "error.h"

#include <stdarg.h>
#include <stdio.h>

bool db_error(DbError *e, const char *code, uint32_t off, const char *fmt, ...) {
    if (e->set) return false;
    e->set = true;
    e->code = code;
    e->off = off;
    e->hint[0] = 0;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(e->message, sizeof e->message, fmt, ap);
    va_end(ap);
    return false;
}

void db_error_hint(DbError *e, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(e->hint, sizeof e->hint, fmt, ap);
    va_end(ap);
}
