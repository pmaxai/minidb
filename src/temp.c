/* TEMP objects: see temp.h. */
#include "temp.h"

#include <string.h>

#include "fkey.h"
#include "trigger.h"

static bool same(const char *a, const char *b) { return ascii_casecmp_n(a, strlen(a), b, strlen(b)) == 0; }

void temps_move(Catalog *from, HashMap *vfrom, Catalog *to, HashMap *vto) {
    VEC(Table *) v = {0};
    size_t it = 0;
    const HmEntry *e;
    while (hm_next(&from->tables, &it, &e)) {
        Table *t = e->value;
        if (t->temp && !catalog_find(to, t->name)) vec_push(&v, t);
    }
    for (size_t i = 0; i < v.len; i++) {
        catalog_detach(from, v.items[i]->name);
        catalog_put(to, v.items[i]);
    }
    vec_free(&v);
    vindex_temps_move(vfrom, vto, to);
}

/* ---- statements on them ---- */

static const Table *temp_named(Db *db, const char *name) {
    const Table *t = catalog_find(&db->catalog, name);
    return t && t->temp ? t : NULL;
}

/* A change of rows there starts nothing elsewhere. */
static bool rows_alone(Db *db, const char *name) {
    const Table *t = temp_named(db, name);
    return t && !has_triggers(db, t) && !fk_matters(db, t);
}

bool temp_only(Db *db, const Stmt *st) {
    switch (st->kind) {
    case ST_INSERT: return rows_alone(db, st->insert->table);
    case ST_UPDATE: return rows_alone(db, st->update->table);
    case ST_DELETE: return rows_alone(db, st->del->table);
    case ST_CREATE_TABLE: return st->create->temp;
    case ST_CREATE_VIEW: return st->view->temp;
    case ST_CREATE_INDEX: return temp_named(db, st->index->table) != NULL;
    case ST_CREATE_VECTOR_INDEX: return temp_named(db, st->vindex->table) != NULL;
    case ST_CREATE_TRIGGER: return st->trigger->temp || temp_named(db, st->trigger->table);
    case ST_DROP_TABLE: {
        const Table *t = temp_named(db, st->drop->name);
        return t && !fk_matters(db, t);
    }
    case ST_DROP_VIEW: return temp_named(db, st->view->name) != NULL;
    case ST_DROP_INDEX: {
        const Table *t = index_table(db, st->drop_index->name);
        return t && t->temp;
    }
    case ST_DROP_TRIGGER: {
        size_t at;
        const Table *t = trigger_find(db, st->trigger->name, &at);
        return t && t->temp;
    }
    default: return false;
    }
}

/* ---- TEMP triggers ---- */

Table *temp_triggers_for(Db *db, Table *t) {
    if (t->temp) return table_for_write(db, t);
    Table *h = catalog_find(&db->catalog, TEMP_TRIGGERS);
    if (h) return table_for_write(db, h);
    h = catalog_create(&db->catalog, TEMP_TRIGGERS);
    h->temp = true;
    table_add_column(h, "none", "");
    txn_mark_new(db, h);
    db->temp_triggers = true;
    return h;
}

const Table *temp_triggers(Db *db) { return db->temp_triggers ? catalog_find(&db->catalog, TEMP_TRIGGERS) : NULL; }

bool has_triggers(Db *db, const Table *t) {
    const Table *h = t->triggers.len ? NULL : temp_triggers(db);
    for (size_t i = 0; h && i < h->triggers.len; i++) {
        if (same(h->triggers.items[i].on, t->name)) return true;
    }
    return t->triggers.len > 0;
}

void temp_triggers_drop(Db *db, const char *table) {
    const Table *h = temp_triggers(db);
    Table *w = NULL;
    for (size_t i = h ? h->triggers.len : 0; i-- > 0;) {
        if (!same(h->triggers.items[i].on, table)) continue;
        if (!w) h = w = table_for_write(db, (Table *)h);
        trigger_remove(w, i);
    }
}
