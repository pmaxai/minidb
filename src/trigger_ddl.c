/* CREATE TRIGGER, DROP TRIGGER: see trigger.h. */
#include <stdlib.h>
#include <string.h>

#include "parser.h"
#include "store.h"
#include "trigger.h"

static bool same(const char *a, const char *b) { return ascii_casecmp_n(a, strlen(a), b, strlen(b)) == 0; }

/* The table (or view) with the trigger called name, and its place there. */
static Table *find_trigger(Db *db, const char *name, size_t *at) {
    size_t it = 0;
    const HmEntry *e;
    while (hm_next(&db->catalog.tables, &it, &e)) {
        Table *t = e->value;
        for (size_t i = 0; i < t->triggers.len; i++) {
            if (same(t->triggers.items[i].name, name)) {
                *at = i;
                return t;
            }
        }
    }
    return NULL;
}

/* The text kept, as SQLite does: from the name on, without IF NOT EXISTS. */
static char *kept_text(const TriggerDef *d, const char *text) {
    StrBuf sb = {0};
    sb_puts(&sb, "CREATE TRIGGER ");
    sb_append(&sb, text + d->name_off, d->end_off - d->name_off);
    char *s = xstrndup(sb.buf, sb.len);
    sb_free(&sb);
    return s;
}

bool exec_create_trigger(Db *db, const Stmt *st, const char *text, Output *out, DbError *err) {
    const TriggerDef *d = st->trigger;
    if (!name_allowed(d->name, d->name_off, err)) return false;
    size_t at;
    if (find_trigger(db, d->name, &at)) {
        if (d->if_not_exists) {
            out_changes(out, 0);
            return true;
        }
        db_error(err, "syntax_error", d->name_off, "trigger %s already exists", d->name);
        db_error_hint(err, "choose another name, or DROP TRIGGER \"%s\" first", d->name);
        return false;
    }
    if (ascii_casecmp_n(d->table, strlen(d->table) < 7 ? strlen(d->table) : 7, "sqlite_", 7) == 0 ||
        ascii_casecmp_n(d->table, strlen(d->table) < 7 ? strlen(d->table) : 7, "minidb_", 7) == 0) {
        db_error(err, "syntax_error", d->table_off, "cannot create trigger on system table");
        db_error_hint(err, "expected one of the database's own tables or views");
        return false;
    }
    Table *t = db_table(db, d->table);
    if (!t) {
        db_error(err, "no_such_table", d->table_off, "no such table: main.%s", d->table);
        table_list_hint(db, err, d->table);
        return false;
    }
    if (t->fts) {
        db_error(err, "syntax_error", d->table_off, "cannot create triggers on virtual tables");
        db_error_hint(err, "expected an ordinary table, or a view");
        return false;
    }
    if (d->temp && !t->temp) {
        db_error(err, "syntax_error", st->off, "TEMP triggers on stored tables are not supported");
        db_error_hint(err, "CREATE TRIGGER (without TEMP) and DROP TRIGGER %s when it is no longer wanted", d->name);
        return false;
    }
    if (t->view_sql ? d->time != TR_INSTEAD : d->time == TR_INSTEAD) {
        static const char *const times[] = {"BEFORE", "AFTER", "INSTEAD OF"};
        db_error(err, "syntax_error", d->table_off, "cannot create %s trigger on %s: %s", times[d->time], t->view_sql ? "view" : "table", d->table);
        if (t->view_sql) db_error_hint(err, "expected INSTEAD OF: a view has no rows of its own to change");
        else db_error_hint(err, "expected BEFORE or AFTER: INSTEAD OF is for views");
        return false;
    }
    for (int i = 0; i < d->ncols && !t->view_sql; i++) {
        if (table_find_column(t, d->cols[i]) >= 0 || names_rowid(t, d->cols[i])) continue;
        db_error(err, "no_such_column", d->col_offs[i], "no such column: %s", d->cols[i]);
        column_list_hint(err, t, d->cols[i]);
        return false;
    }
    Table *w = table_for_write(db, t);
    vec_push(&w->triggers, ((Trigger){xstrndup(d->name, strlen(d->name)), kept_text(d, text), (int)d->event, catalog_next_seq()}));
    out_changes(out, 0);
    return true;
}

bool exec_drop_trigger(Db *db, const Stmt *st, Output *out, DbError *err) {
    const TriggerDef *d = st->trigger;
    size_t at;
    Table *t = find_trigger(db, d->name, &at);
    if (!t) {
        if (d->if_exists) {
            out_changes(out, 0);
            return true;
        }
        db_error(err, "syntax_error", d->name_off, "no such trigger: %s", d->name);
        NameHint h;
        name_hint_init(&h, d->name);
        size_t it = 0;
        const HmEntry *e;
        while (hm_next(&db->catalog.tables, &it, &e)) {
            const Table *x = e->value;
            for (size_t i = 0; i < x->triggers.len; i++) name_hint_add(&h, x->triggers.items[i].name);
        }
        name_hint_set(&h, err, "triggers");
        return false;
    }
    t = table_for_write(db, t->cold ? db_table(db, t->name) : t);
    trigger_clear(&t->triggers.items[at]);
    memmove(&t->triggers.items[at], &t->triggers.items[at + 1], sizeof(Trigger) * (t->triggers.len - at - 1));
    t->triggers.len--;
    out_changes(out, 0);
    return true;
}
