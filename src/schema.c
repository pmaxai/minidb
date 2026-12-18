/* minidb_schema (SPEC stage 9): see exec_int.h. */
#include "exec_int.h"

#include <stdlib.h>
#include <string.h>

static void put_name(StrBuf *sb, const char *s) {
    bool plain = (s[0] >= 'a' && s[0] <= 'z') || (s[0] >= 'A' && s[0] <= 'Z') || s[0] == '_';
    for (const char *p = s; *p && plain; p++) {
        plain = (*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || *p == '_';
    }
    if (plain) {
        sb_puts(sb, s);
        return;
    }
    sb_putc(sb, '"');
    for (const char *p = s; *p; p++) {
        if (*p == '"') sb_putc(sb, '"');
        sb_putc(sb, *p);
    }
    sb_putc(sb, '"');
}

static void put_cols(StrBuf *sb, const Table *t, const int *cols, int n) {
    sb_puts(sb, " (");
    for (int i = 0; i < n; i++) {
        if (i) sb_puts(sb, ", ");
        put_name(sb, t->cols[cols[i]].name);
    }
    sb_putc(sb, ')');
}

void schema_table_sql(StrBuf *sb, const Table *t) {
    sb_puts(sb, "CREATE TABLE ");
    put_name(sb, t->name);
    sb_puts(sb, " (");
    for (int i = 0; i < t->ncols; i++) {
        const Column *c = &t->cols[i];
        if (i) sb_puts(sb, ", ");
        put_name(sb, c->name);
        if (c->decl_type && c->decl_type[0]) sb_printf(sb, " %s", c->decl_type);
        if (i == t->ipk) sb_puts(sb, " PRIMARY KEY");
        if (c->not_null) sb_puts(sb, " NOT NULL");
        if (c->default_sql) sb_printf(sb, " DEFAULT %s", c->default_sql);
        if (c->gen_sql) sb_printf(sb, " GENERATED ALWAYS AS (%s) STORED", c->gen_sql);
    }
    for (size_t k = 0; k < t->keys.len; k++) {
        const TableKey *key = &t->keys.items[k];
        if (key->name) continue; /* a unique index: its own row */
        sb_puts(sb, key->primary ? ", PRIMARY KEY" : ", UNIQUE");
        put_cols(sb, t, key->cols, key->n);
    }
    for (int i = 0; i < t->nchecks; i++) sb_printf(sb, ", CHECK (%s)", t->checks[i]);
    sb_putc(sb, ')');
}

static void add_row(Table *out, const char *type, const char *name, const char *table, StrBuf *sql) {
    Value vals[4] = {v_text(type, (uint32_t)strlen(type)), v_text(name, (uint32_t)strlen(name)),
                     v_text(table, (uint32_t)strlen(table)), v_text(sb_cstr(sql), (uint32_t)sql->len)};
    table_insert(out, vals);
    sb_clear(sql);
}

static void add_index(Table *out, const Table *t, const TableKey *k, bool unique, StrBuf *sql) {
    sb_printf(sql, "CREATE %sINDEX ", unique ? "UNIQUE " : "");
    put_name(sql, k->name);
    sb_puts(sql, " ON ");
    put_name(sql, t->name);
    put_cols(sql, t, k->cols, k->n);
    add_row(out, "index", k->name, t->name, sql);
}

static int by_name(const void *a, const void *b) {
    const Table *x = *(Table *const *)a, *y = *(Table *const *)b;
    return ascii_casecmp_n(x->name, strlen(x->name), y->name, strlen(y->name));
}

Table *schema_table(Db *db) {
    Table *out = table_new("minidb_schema");
    table_add_column(out, "type", "TEXT");
    table_add_column(out, "name", "TEXT");
    table_add_column(out, "table_name", "TEXT");
    table_add_column(out, "sql", "TEXT");
    size_t n = db->catalog.tables.len, it = 0, k = 0;
    Table **ts = xmalloc(sizeof(Table *) * (n + 1));
    const HmEntry *e;
    while (k < n && hm_next(&db->catalog.tables, &it, &e)) ts[k++] = e->value;
    qsort(ts, k, sizeof *ts, by_name);
    StrBuf sql;
    sb_init(&sql);
    for (size_t i = 0; i < k; i++) {
        const Table *t = ts[i];
        schema_table_sql(&sql, t);
        add_row(out, "table", t->name, t->name, &sql);
        for (size_t j = 0; j < t->keys.len; j++) {
            if (t->keys.items[j].name) add_index(out, t, &t->keys.items[j], true, &sql);
        }
        for (size_t j = 0; j < t->indexes.len; j++) add_index(out, t, &t->indexes.items[j], false, &sql);
        size_t nv = vindex_list(db, t->name, NULL, 0);
        VecIndexInfo *vi = xmalloc(sizeof *vi * (nv + 1));
        vindex_list(db, t->name, vi, nv);
        for (size_t j = 0; j < nv; j++) {
            sb_puts(&sql, "CREATE VECTOR INDEX ");
            put_name(&sql, vi[j].name);
            sb_puts(&sql, " ON ");
            put_name(&sql, t->name);
            sb_puts(&sql, " (");
            put_name(&sql, t->cols[vi[j].col].name);
            sb_printf(&sql, ") METRIC %s USING %s", vi[j].metric, vi[j].method);
            add_row(out, "index", vi[j].name, t->name, &sql);
        }
        free(vi);
    }
    sb_free(&sql);
    free(ts);
    return out;
}
