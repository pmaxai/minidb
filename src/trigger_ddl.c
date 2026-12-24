/* CREATE TRIGGER, DROP TRIGGER: see trigger.h. */
#include <stdlib.h>
#include <string.h>

#include "parser.h"
#include "store.h"
#include "temp.h"
#include "trigger.h"

static bool same(const char *a, const char *b) { return ascii_casecmp_n(a, strlen(a), b, strlen(b)) == 0; }

Table *trigger_find(Db *db, const char *name, size_t *at) {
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

void trigger_remove(Table *t, size_t at) {
    trigger_clear(&t->triggers.items[at]);
    memmove(&t->triggers.items[at], &t->triggers.items[at + 1], sizeof(Trigger) * (t->triggers.len - at - 1));
    t->triggers.len--;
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
    if (trigger_find(db, d->name, &at)) {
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
    Table *t = catalog_find(&db->catalog, d->table);
    if (t && !table_def_only(db, t)) t = db_table(db, d->table);
    if (!t || schema_mismatch(t, d->table_schema) || (t->temp && d->schema == 'm')) {
        return table_not_there(db, d->table_schema ? d->table_schema : d->temp ? 0 : 'm', d->table, d->table_off, err);
    }
    if (t->fts) {
        db_error(err, "syntax_error", d->table_off, "cannot create triggers on virtual tables");
        db_error_hint(err, "expected an ordinary table, or a view");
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
    char *on = d->temp && !t->temp ? xstrndup(t->name, strlen(t->name)) : NULL;
    Table *w = d->temp ? temp_triggers_for(db, t) : table_for_def(db, t);
    vec_push(&w->triggers, ((Trigger){xstrndup(d->name, strlen(d->name)), kept_text(d, text), on, (int)d->event, catalog_next_seq()}));
    out_changes(out, 0);
    return true;
}

bool exec_drop_trigger(Db *db, const Stmt *st, Output *out, DbError *err) {
    const TriggerDef *d = st->trigger;
    size_t at;
    Table *t = trigger_find(db, d->name, &at);
    if (!t || schema_mismatch(t, d->schema)) {
        if (d->if_exists) {
            out_changes(out, 0);
            return true;
        }
        db_error(err, "syntax_error", d->name_off, "no such trigger: %s%s", schema_prefix(d->schema), d->name);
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
    t = table_for_def(db, t);
    trigger_remove(t, at);
    out_changes(out, 0);
    return true;
}
