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

/* SPEC stage 9: every error has a hint. Errors whose code path gave none
 * get a short generic one for their code. */
void db_error_default_hint(DbError *e) {
    if (!e->set || e->hint[0]) return;
    static const struct {
        const char *code, *hint;
    } hints[] = {
        {"syntax_error", "check the statement at this position against the SQL syntax"},
        {"no_such_function", "no function with a similar name exists; check the name"},
        {"no_such_table", "create the table first, or check its name"},
        {"no_such_column", "check the column name and the tables in FROM"},
        {"table_exists", "use CREATE TABLE IF NOT EXISTS, or DROP TABLE first"},
        {"index_exists", "use CREATE INDEX IF NOT EXISTS, or DROP INDEX first"},
        {"no_such_index", "no index has this name; SELECT * FROM minidb_schema lists them"},
        {"constraint_error", "the change would break the table's constraints or indexes"},
        {"duplicate_column", "column names must be unique within a table"},
        {"misuse_of_aggregate", "aggregates are allowed in the SELECT list, HAVING and ORDER BY"},
        {"transaction_error", "BEGIN starts a transaction, COMMIT or ROLLBACK ends it"},
    };
    for (size_t i = 0; i < sizeof hints / sizeof *hints; i++) {
        if (e->code && strcmp(e->code, hints[i].code) == 0) {
            db_error_hint(e, "%s", hints[i].hint);
            return;
        }
    }
    db_error_hint(e, "see the message; error codes are listed in docs/USAGE.md");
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
