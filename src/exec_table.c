/* CREATE TABLE (also … AS SELECT) and DROP TABLE. */
#include "dml.h"
#include "fts_index.h"
#include "parser.h"
#include "store.h"

#include <string.h>

/* SQLite checks CHECK and generated-column expressions when the table is
 * created (unknown columns and functions; DEFAULTs only when used): parse
 * and bind each against the new table, errors at their place in the
 * statement. */
static bool expr_text_ok(Db *db, const SourceList *sl, const char *text, uint32_t at, DbError *err) {
    Expr *e = parse_expression(&db->stmt_arena, text, strlen(text), err);
    if (e && bind_expr(e, sl, err) && agg_check_where(e, err)) return true;
    err->off += at;
    return false;
}

static bool create_exprs_ok(Db *db, Table *t, const CreateTable *c, DbError *err) {
    SourceList sl;
    Source src;
    if (!single_source(db, t->name, 0, c->name_off, &sl, &src, err)) return false;
    for (int i = 0; i < c->nchecks; i++) {
        if (!expr_text_ok(db, &sl, c->checks[i], c->check_offs[i], err)) return false;
    }
    for (int i = 0; i < c->ncols; i++) {
        const ColumnDef *cd = &c->cols[i];
        if (cd->gen_sql && !expr_text_ok(db, &sl, cd->gen_sql, cd->gen_expr_off, err)) return false;
    }
    return true;
}

/* CREATE TABLE name AS query: the table takes the result columns (names
 * made unique with ":1", ":2"…, declared types from their affinity as
 * SQLite: INT, REAL, TEXT, NUM or none) and then the rows. */
typedef struct CtasSink {
    Db *db;
    const CreateTable *c;
    Table *t;
    long long rows;
} CtasSink;

static bool ctas_begin(RowSink *k, int ncols, const char *const *names) {
    CtasSink *cs = k->ud;
    cs->t = catalog_create(&cs->db->catalog, cs->c->name);
    cs->t->temp = cs->c->temp;
    txn_mark_new(cs->db, cs->t);
    for (int i = 0; i < ncols; i++) {
        const char *name = names[i];
        for (int n = 1;; n++) {
            bool taken = false;
            for (int j = 0; j < i && !taken; j++) {
                const char *o = cs->t->cols[j].name;
                taken = ascii_casecmp_n(o, strlen(o), name, strlen(name)) == 0;
            }
            if (!taken) break;
            char buf[32];
            int bn = snprintf(buf, sizeof buf, ":%d", n);
            size_t nl = strlen(names[i]);
            char *nm = arena_alloc_raw(&cs->db->stmt_arena, nl + (size_t)bn + 1);
            memcpy(nm, names[i], nl);
            memcpy(nm + nl, buf, (size_t)bn + 1);
            name = nm;
        }
        int aff = k->aff ? k->aff[i] : -1;
        const char *type = aff == AFF_INTEGER ? "INT" : aff == AFF_REAL ? "REAL" : aff == AFF_TEXT ? "TEXT"
                         : aff == AFF_NUMERIC ? "NUM" : "";
        table_add_column(cs->t, name, type);
    }
    return true;
}

static bool ctas_row(RowSink *k, const Value *vals) {
    CtasSink *cs = k->ud;
    Table *t = cs->t;
    Value *v = arena_alloc(&cs->db->stmt_arena, sizeof(Value) * ((size_t)t->ncols + 1));
    for (int i = 0; i < t->ncols; i++) v[i] = apply_affinity(&cs->db->stmt_arena, vals[i], t->cols[i].aff);
    table_insert(t, v);
    cs->rows++;
    return true;
}

bool exec_create_table(Db *db, CreateTable *c, Output *out, DbError *err) {
    if (c->temp && db->hub) { /* (the server's sessions share one catalog) */
        db_error(err, "syntax_error", c->name_off, "TEMP tables are not supported by the server yet");
        db_error_hint(err, "create a table with a name of the session's own and drop it at the end");
        return false;
    }
    if (catalog_find(&db->catalog, c->name)) {
        if (c->if_not_exists) {
            out_changes(out, 0);
            return true;
        }
        return db_error(err, "table_exists", c->name_off, "table %s already exists", c->name);
    }
    if (c->as_query) {
        CtasSink cs = {db, c, NULL, 0};
        RowSink sink = {ctas_begin, ctas_row, &cs, err, NULL, NULL, NULL};
        if (!run_select(db, c->as_query, &sink, err, NULL)) {
            if (cs.t) catalog_drop(&db->catalog, c->name);
            return false;
        }
        out_changes(out, cs.rows);
        return true;
    }
    for (int i = 0; i < c->ncols; i++) {
        for (int j = 0; j < i; j++) {
            const char *x = c->cols[i].name, *y = c->cols[j].name;
            if (ascii_casecmp_n(x, strlen(x), y, strlen(y)) == 0) {
                return db_error(err, "syntax_error", c->name_off, "duplicate column name: %s", x);
            }
        }
    }
    Table *t = catalog_create(&db->catalog, c->name);
    t->temp = c->temp;
    txn_mark_new(db, t);
    if (c->module) {
        if (!fts_table_create(t, c, false, err)) {
            catalog_drop(&db->catalog, c->name);
            return false;
        }
        out_changes(out, 0);
        return true;
    }
    for (int i = 0; i < c->ncols; i++) {
        table_add_column(t, c->cols[i].name, c->cols[i].type);
        t->cols[i].coll = c->cols[i].coll;
    }
    if (!table_set_constraints(t, c, err) || !create_exprs_ok(db, t, c, err) || (c->strict && !table_set_strict(t, err))) {
        catalog_drop(&db->catalog, c->name);
        return false;
    }
    out_changes(out, 0);
    return true;
}

bool exec_drop_table(Db *db, DropTable *d, Output *out, DbError *err) {
    const Table *dv = catalog_find(&db->catalog, d->name);
    if (dv && dv->view_sql) {
        db_error(err, "syntax_error", d->name_off, "use DROP VIEW to delete view %s", d->name);
        db_error_hint(err, "%s is a view, not a table", d->name);
        return false;
    }
    Table *found = catalog_find(&db->catalog, d->name);
    if (!found || schema_mismatch(found, d->schema)) {
        if (d->if_exists) {
            out_changes(out, 0);
            return true;
        }
        db_error(err, "no_such_table", d->name_off, "no such table: %s%s", schema_prefix(d->schema), d->name);
        table_list_hint(db, err, d->name);
        return false;
    }
    drop_table_indexes(db, d->name);
    txn_drop_table(db, catalog_find(&db->catalog, d->name));
    out_changes(out, 0);
    return true;
}
