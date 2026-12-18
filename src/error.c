#include "error.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "util.h"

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

void name_hint_init(NameHint *h, const char *want) {
    memset(h, 0, sizeof *h);
    h->want = want;
    h->best_d = 3;
}

void name_hint_add(NameHint *h, const char *name) {
    int d = name_distance(h->want, name, 2);
    if (d < h->best_d) {
        h->best_d = d;
        h->best = name;
    }
    if (h->count < 20 && h->len + strlen(name) + 3 < sizeof h->list) {
        h->len += (size_t)snprintf(h->list + h->len, sizeof h->list - h->len, "%s%s", h->count ? ", " : "", name);
        h->count++;
    }
}

void name_hint_set(NameHint *h, DbError *err, const char *what) {
    if (h->best && h->count) db_error_hint(err, "did you mean '%s'? %s: %s", h->best, what, h->list);
    else if (h->count) db_error_hint(err, "%s: %s", what, h->list);
}
