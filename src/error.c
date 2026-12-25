#include "error.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "util.h"

bool db_error(DbError *e, const char *code, uint32_t off, const char *fmt, ...) {
    if (e->set) return false;
    e->set = true;
    e->ran = false;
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
        {"misuse_of_aggregate", "aggregates are allowed in the SELECT list, HAVING and ORDER BY"},
        {"transaction_error", "BEGIN starts a transaction, COMMIT or ROLLBACK ends it"},
    };
    /* what a message says is not allowed, and the way out (first the parts
     * that others hold) */
    static const struct {
        const char *part, *hint;
    } says[] = {
        {"duplicate column name", "expected column names that differ (letter case does not count): rename or leave out one of them"},
        {"cannot add a PRIMARY KEY or UNIQUE column", "add the column without the constraint, then CREATE UNIQUE INDEX on it; a new PRIMARY KEY needs a new table"},
        {"cannot add a STORED column", "expected a VIRTUAL generated column in ALTER TABLE ADD COLUMN; for STORED ones make a new table and copy the rows"},
        {"after add column", "expected a column that suits the rows there are: check its default value and constraints"},
        {"no other columns exist", "a table keeps at least one column: DROP TABLE removes all of it"},
        {"cannot drop PRIMARY KEY column", "expected a column that is no key: make a new table without it, and copy the rows with INSERT INTO … SELECT"},
        {"error in index", "an index uses the column: DROP INDEX first"},
        {"after drop column", "a constraint, a generated column or a view uses the column: change that first"},
        {"cannot drop", "a constraint uses the column: make a new table without it, and copy the rows with INSERT INTO … SELECT"},
        {"cannot override", "expected OVER (name …) to add only what WINDOW name leaves out"},
        {"near \"*\"", "* stands alone in the SELECT list, after a table's name (t.*) or in count(*)"},
        {"missing datatype", "expected one of INT, INTEGER, REAL, TEXT, BLOB and ANY after the column's name: STRICT tables need a type"},
        {"do not have the same number of result columns", "expected as many columns in every SELECT of UNION, INTERSECT and EXCEPT: add NULL AS name where one is missing"},
        {"term out of range", "a number in ORDER BY or GROUP BY is the place of a result column, counted from 1"},
        {"does not match any column in the result set", "expected the name or the place of a result column: after UNION, INTERSECT or EXCEPT, ORDER BY sorts the result; put it into a "
                                                         "subquery to sort by something else"},
        {"cannot have a default value", "expected either DEFAULT or AS (…): a generated column is always computed"},
        {"more than one primary key", "expected one PRIMARY KEY; for several columns write PRIMARY KEY (a, b) after the last column"},
        {"AUTOINCREMENT", "expected INTEGER PRIMARY KEY AUTOINCREMENT, with the type INTEGER; ids count up without AUTOINCREMENT, too"},
        {"subqueries prohibited", "expected an expression of the row's own columns: check other tables with a query of its own"},
        {"non-deterministic functions prohibited", "expected functions that give the same for the same row (not random() or datetime('now')): use DEFAULT for such values"},
        {"is not supported in", "expected an expression of the row's own columns, without parameters, aggregates and window functions"},
        {"is not constant", "expected a constant or an expression in brackets without column names: DEFAULT 0, DEFAULT 'x', DEFAULT (datetime('now'))"},
        {"generated column loop", "expected a generated column computed from others, not from itself (also not by way of another one)"},
        {"generated columns cannot be part of the PRIMARY KEY", "expected ordinary columns in the PRIMARY KEY; a UNIQUE index may hold generated ones"},
        {"at least one non-generated column", "expected one ordinary column or more besides the generated ones"},
        {"subqueries are not allowed here", "expected an expression without SELECT here: run the query first, or use INSERT INTO … SELECT"},
        {"ESCAPE expression", "expected one character after ESCAPE, e.g. LIKE '10\\%' ESCAPE '\\'"},
        {"row value misused", "a row value (a, b) is for comparisons with another of the same size, e.g. (a, b) = (1, 2), (a, b) IN (SELECT …)"},
        {"no tables specified", "* needs a FROM: SELECT * FROM table"},
        {"unable to use function MATCH", "expected the name of an fts5 table of FROM (or one of its columns) before MATCH: SELECT … FROM docs WHERE docs MATCH 'word'"},
        {"in the requested context", "its first argument is the name of an fts5 table of FROM, in a query with MATCH on it"},
        {"unknown fts5 command", "expected 'rebuild', 'optimize', 'delete' or 'delete-all' as the value of the column named as the table"},
        {"FILTER", "expected FILTER (WHERE …) after an aggregate: count, sum, total, avg, min, max, group_concat, json_group_array, json_group_object"},
        {"variable number", "expected ?1 to ?32766, or names such as :id"},
        {"hex literal too big", "expected 16 digits at most after 0x (64 bits); longer ones are blobs: x'…'"},
        {"malformed blob literal", "expected pairs of digits 0-9 and a-f: x'00ff'"},
        {"unrecognized token", "expected SQL: texts stand in '…' (a quote in them twice), names with other characters in \"…\""},
        {"all VALUES must have", "expected as many values in every row (…) of VALUES as in the first"},
        {"values for", "expected one value for every column named, in their order"},
        {"circular reference", "a query cannot read itself: WITH RECURSIVE name AS (first rows UNION ALL SELECT … FROM name) can"},
        {"recursive", "a recursive select reads the table once, in FROM, and sees the rows of the step before; count and rank in the query that reads the result"},
        {"no such index", "expected the name of an index of the table after INDEXED BY; SELECT * FROM minidb_schema lists them"},
        {"columns assigned", "expected as many values as columns: SET (a, b) = (1, 2) or = (SELECT x, y …)"},
        {"sub-select returns", "expected a subquery with that many columns; as a value it has one: name the column wanted instead of *"},
    };
    if (strcmp(e->message, "integer overflow") == 0) {
        db_error_hint(e, "the result does not fit in 64 bits: total(x) and x * 1.0 count in REAL numbers");
        return;
    }
    for (size_t i = 0; e->code && strcmp(e->code, "syntax_error") == 0 && i < sizeof says / sizeof *says; i++) {
        if (strstr(e->message, says[i].part)) {
            db_error_hint(e, "%s", says[i].hint);
            return;
        }
    }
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
    if (d < h->best_d) h->best_d = d, h->nbest = 0;
    if (d < 3 && d == h->best_d && h->nbest < 3) {
        bool again = false;
        for (int i = 0; i < h->nbest; i++) again = again || strcmp(h->best[i], name) == 0;
        if (!again) h->best[h->nbest++] = name;
    }
    if (h->count < 20 && h->len + strlen(name) + 3 < sizeof h->list) {
        h->len += (size_t)snprintf(h->list + h->len, sizeof h->list - h->len, "%s%s", h->count ? ", " : "", name);
        h->count++;
    }
}

void name_hint_best(const NameHint *h, const char *before, const char *after, char *out, size_t size) {
    size_t n = 0;
    out[0] = 0;
    for (int i = 0; i < h->nbest && n < size; i++) {
        n += (size_t)snprintf(out + n, size - n, "%s%s%s%s", i == 0 ? "" : i + 1 < h->nbest ? ", " : " or ", before, h->best[i], after);
    }
}

void name_hint_set(NameHint *h, DbError *err, const char *what) {
    char best[256];
    name_hint_best(h, "'", "'", best, sizeof best);
    if (h->nbest && h->count) db_error_hint(err, "did you mean %s? %s: %s", best, what, h->list);
    else if (h->count) db_error_hint(err, "%s: %s", what, h->list);
}
