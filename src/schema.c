/* minidb_schema (SPEC stage 9): see exec_int.h. */
#include "fts.h"
#include "exec_int.h"
#include "fkey.h"
#include "store.h"
#include "model.h"
#include "parse_int.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void sb_quoted(StrBuf *sb, const char *s) {
    sb_putc(sb, '"');
    for (const char *p = s; *p; p++) {
        if (*p == '"') sb_putc(sb, '"');
        sb_putc(sb, *p);
    }
    sb_putc(sb, '"');
}

void sb_name(StrBuf *sb, const char *s) {
    bool plain = (s[0] >= 'a' && s[0] <= 'z') || (s[0] >= 'A' && s[0] <= 'Z') || s[0] == '_';
    for (const char *p = s; *p && plain; p++) {
        plain = (*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || *p == '_';
    }
    if (plain) { /* (keywords need quotes too) */
        const Token t = {TK_IDENT, 0, (uint32_t)strlen(s), s};
        plain = !is_reserved_word(&t);
    }
    if (plain) {
        sb_puts(sb, s);
        return;
    }
    sb_quoted(sb, s);
}

void sb_new_name(StrBuf *sb, const NewName *to, bool was_quoted) {
    if (to->quoted || was_quoted) sb_quoted(sb, to->s);
    else sb_puts(sb, to->s);
}

static void put_cols(StrBuf *sb, const Table *t, const int *cols, int n, const int *colls, const bool *desc) {
    sb_puts(sb, " (");
    for (int i = 0; i < n; i++) {
        if (i) sb_puts(sb, ", ");
        sb_name(sb, t->cols[cols[i]].name);
        if (colls && colls[i] >= 0) sb_printf(sb, " COLLATE %s", collation_name(colls[i]));
        if (desc && desc[i]) sb_puts(sb, " DESC");
    }
    sb_putc(sb, ')');
}

static void put_conflict(StrBuf *sb, int oc) {
    static const char *const word[] = {"", "ABORT", "IGNORE", "REPLACE", "FAIL", "ROLLBACK"};
    if (oc != OC_NONE) sb_printf(sb, " ON CONFLICT %s", word[oc]);
}

static bool col_in_pk(const Table *t, int c) {
    if (c == t->ipk) return true;
    for (size_t k = 0; k < t->keys.len; k++) {
        const TableKey *key = &t->keys.items[k];
        for (int i = 0; key->primary && i < key->n; i++) {
            if (key->cols[i] == c) return true;
        }
    }
    return false;
}

void schema_table_sql(StrBuf *sb, const Table *t) {
    if (t->fts) {
        sb_puts(sb, t->fts->sql);
        return;
    }
    sb_puts(sb, "CREATE TABLE ");
    sb_name(sb, t->name);
    sb_puts(sb, " (");
    for (int i = 0; i < t->ncols; i++) {
        const Column *c = &t->cols[i];
        if (i) sb_puts(sb, ", ");
        sb_name(sb, c->name);
        if (c->decl_type && c->decl_type[0]) sb_printf(sb, " %s", c->decl_type);
        if (c->coll) sb_printf(sb, " COLLATE %s", collation_name(c->coll));
        if (i == t->ipk) {
            sb_puts(sb, " PRIMARY KEY");
            put_conflict(sb, t->ipk_conflict);
            if (t->autoinc) sb_puts(sb, " AUTOINCREMENT");
        }
        if (c->not_null && !(t->norowid && col_in_pk(t, i))) {
            sb_puts(sb, " NOT NULL");
            put_conflict(sb, c->nn_conflict);
        }
        if (c->default_sql) sb_printf(sb, " DEFAULT %s", c->default_sql);
        for (int k = 0; k < t->nchecks; k++) {
            if (t->checks[k].col == i) sb_printf(sb, " CHECK (%s)", t->checks[k].sql);
        }
        for (size_t k = 0; k < t->fkeys.len; k++) {
            if (t->fkeys.items[k].of_column && t->fkeys.items[k].cols[0] == i) fk_sql(sb, &t->fkeys.items[k]);
        }
        if (c->gen_sql) sb_printf(sb, " GENERATED ALWAYS AS (%s)%s", c->gen_sql, c->gen_stored ? " STORED" : "");
    }
    for (size_t k = 0; k < t->keys.len; k++) {
        const TableKey *key = &t->keys.items[k];
        if (key->name) continue; /* a unique index: its own row */
        sb_puts(sb, key->primary ? ", PRIMARY KEY" : ", UNIQUE");
        put_cols(sb, t, key->cols, key->n, key->colls, key->desc);
        put_conflict(sb, key->conflict);
    }
    for (int i = 0; i < t->nchecks; i++) {
        if (t->checks[i].col < 0) sb_printf(sb, ", CHECK (%s)", t->checks[i].sql);
    }
    for (size_t k = 0; k < t->fkeys.len; k++) {
        const ForeignKey *f = &t->fkeys.items[k];
        if (f->of_column) continue;
        sb_puts(sb, ", FOREIGN KEY");
        put_cols(sb, t, f->cols, f->n, NULL, NULL);
        fk_sql(sb, f);
    }
    sb_putc(sb, ')');
    if (t->norowid) sb_puts(sb, t->strict ? " WITHOUT ROWID, STRICT" : " WITHOUT ROWID");
    else if (t->strict) sb_puts(sb, " STRICT");
}

/* sql empty: SQLite's own index of a UNIQUE or PRIMARY KEY, without a text. */
static void add_row(Table *out, const char *type, const char *name, const char *table, StrBuf *sql) {
    Value vals[5] = {v_text(type, (uint32_t)strlen(type)), v_text(name, (uint32_t)strlen(name)),
                     v_text(table, (uint32_t)strlen(table))};
    int n = 3;
    if (out->ncols == 5) vals[n++] = v_int(strcmp(type, "view") == 0 || strcmp(type, "trigger") == 0 ? 0 : out->last_rowid + 2); /* (rootpage: any number of its own) */
    vals[n] = sql->len ? v_text(sb_cstr(sql), (uint32_t)sql->len) : v_null();
    table_insert(out, vals);
    sb_clear(sql);
}

/* The indexes that SQLite lists for keys without a name of their own. */
static void add_autoindexes(Table *out, const Table *t, StrBuf *sql) {
    StrBuf name;
    sb_init(&name);
    for (size_t k = 0; k < t->keys.len; k++) {
        if (t->keys.items[k].name || (t->norowid && t->keys.items[k].primary)) continue; /* (that one is the table) */
        sb_clear(&name);
        sb_printf(&name, "sqlite_autoindex_%s_%zu", t->name, k + 1);
        add_row(out, "index", sb_cstr(&name), t->name, sql);
    }
    sb_free(&name);
}

static void add_index(Table *out, const Table *t, const TableKey *k, bool unique, StrBuf *sql) {
    if (k->sql) { /* (as written) */
        sb_puts(sql, k->sql);
        add_row(out, "index", k->name, t->name, sql);
        return;
    }
    sb_printf(sql, "CREATE %sINDEX ", unique ? "UNIQUE " : "");
    sb_name(sql, k->name);
    sb_puts(sql, " ON ");
    sb_name(sql, t->name);
    put_cols(sql, t, k->cols, k->n, k->colls, k->desc);
    add_row(out, "index", k->name, t->name, sql);
}

/* creation order, as sqlite_schema */
static int by_seq(const void *a, const void *b) {
    const Table *x = *(Table *const *)a, *y = *(Table *const *)b;
    return (x->seq > y->seq) - (x->seq < y->seq);
}

/* One listed index of a table: a named key (UNIQUE index), a plain index
 * or a vector index (vi). */
typedef struct Listed {
    uint64_t seq;
    const TableKey *k;
    bool unique;
    VecIndexInfo vi;
    const XIndex *x;
    const Trigger *tr;
} Listed;

static int listed_by_seq(const void *a, const void *b) {
    const Listed *x = a, *y = b;
    return (x->seq > y->seq) - (x->seq < y->seq);
}

/* The listed indexes of t (and its triggers) in creation order (malloc'd;
 * *n of them). */
static Listed *table_indexes(Db *db, const Table *t, bool triggers, size_t *n) {
    size_t nv = vindex_list(db, t->name, NULL, 0);
    Listed *l = xmalloc(sizeof *l * (t->keys.len + t->indexes.len + t->xindexes.len + t->triggers.len + nv + 1));
    size_t k = 0;
    for (size_t j = 0; j < t->triggers.len && triggers; j++) l[k++] = (Listed){.seq = t->triggers.items[j].seq, .tr = &t->triggers.items[j]};
    for (size_t j = 0; j < t->xindexes.len; j++) l[k++] = (Listed){t->xindexes.items[j].seq, NULL, false, {0}, &t->xindexes.items[j], NULL};
    for (size_t j = 0; j < t->keys.len; j++) {
        if (t->keys.items[j].name) l[k++] = (Listed){t->keys.items[j].seq, &t->keys.items[j], true, {0}, NULL, NULL};
    }
    for (size_t j = 0; j < t->indexes.len; j++) l[k++] = (Listed){t->indexes.items[j].seq, &t->indexes.items[j], false, {0}, NULL, NULL};
    VecIndexInfo *vi = xmalloc(sizeof *vi * (nv + 1));
    vindex_list(db, t->name, vi, nv);
    for (size_t j = 0; j < nv; j++) l[k++] = (Listed){vi[j].seq, NULL, false, vi[j], NULL, NULL};
    free(vi);
    qsort(l, k, sizeof *l, listed_by_seq);
    *n = k;
    return l;
}

static void add_listed(Table *out, const Table *t, const Listed *x, StrBuf *sql) {
    if (x->tr) {
        sb_puts(sql, x->tr->sql);
        add_row(out, "trigger", x->tr->name, t->name, sql);
        return;
    }
    if (x->x) { /* (as written, as SQLite keeps it) */
        sb_puts(sql, x->x->sql);
        add_row(out, "index", x->x->name, t->name, sql);
        return;
    }
    if (x->k) {
        add_index(out, t, x->k, x->unique, sql);
        return;
    }
    sb_puts(sql, "CREATE VECTOR INDEX ");
    sb_name(sql, x->vi.name);
    sb_puts(sql, " ON ");
    sb_name(sql, t->name);
    sb_puts(sql, " (");
    sb_name(sql, t->cols[x->vi.col].name);
    sb_printf(sql, ") METRIC %s USING %s", x->vi.metric, x->vi.method);
    add_row(out, "index", x->vi.name, t->name, sql);
}

/* Rows in creation order of tables and indexes together, as
 * sqlite_schema's rowids: an index created after a later table comes
 * after that table. */
Table *schema_table(Db *db, bool sqlite) {
    Table *out = table_new(sqlite ? "sqlite_schema" : "minidb_schema");
    table_add_column(out, "type", "TEXT");
    table_add_column(out, "name", "TEXT");
    table_add_column(out, sqlite ? "tbl_name" : "table_name", "TEXT");
    if (sqlite) table_add_column(out, "rootpage", "INT");
    table_add_column(out, "sql", "TEXT");
    bool sequence = false; /* an AUTOINCREMENT table was listed */
    size_t n = db->catalog.tables.len, it = 0, k = 0;
    Table **ts = xmalloc(sizeof(Table *) * (n + 1));
    const HmEntry *e;
    while (k < n && hm_next(&db->catalog.tables, &it, &e)) {
        const Table *t = e->value;
        if (!t->temp && !is_hidden_name(t->name)) ts[k++] = e->value; /* (TEMP tables: not in the schema, as SQLite's sqlite_schema) */
    }
    qsort(ts, k, sizeof *ts, by_seq);
    /* every table's index list, merged by seq with the tables */
    Listed **lists = xmalloc(sizeof *lists * (k + 1));
    size_t *nl = xcalloc(k + 1, sizeof *nl), *at = xcalloc(k + 1, sizeof *at);
    for (size_t i = 0; i < k; i++) lists[i] = table_indexes(db, ts[i], true, &nl[i]);
    StrBuf sql;
    sb_init(&sql);
    size_t next_table = 0;
    for (;;) {
        /* the smallest seq among the next table and every list head */
        size_t best = SIZE_MAX;
        uint64_t bs = UINT64_MAX;
        for (size_t i = 0; i < next_table; i++) {
            if (at[i] < nl[i] && lists[i][at[i]].seq < bs) bs = lists[i][at[i]].seq, best = i;
        }
        if (next_table < k && ts[next_table]->seq < bs) {
            const Table *nt = ts[next_table];
            if (nt->view_sql) {
                sb_clear(&sql);
                sb_puts(&sql, nt->view_sql);
            } else {
                if (nt->sql) sb_puts(&sql, nt->sql);
                else schema_table_sql(&sql, nt);
            }
            add_row(out, nt->view_sql ? "view" : "table", nt->name, nt->name, &sql);
            if (sqlite) add_autoindexes(out, nt, &sql);
            if (sqlite && nt->autoinc && !sequence) {
                sb_puts(&sql, "CREATE TABLE sqlite_sequence(name,seq)");
                add_row(out, "table", "sqlite_sequence", "sqlite_sequence", &sql);
                sequence = true;
            }
            next_table++;
            continue;
        }
        if (best == SIZE_MAX) break;
        add_listed(out, ts[best], &lists[best][at[best]++], &sql);
    }
    sb_free(&sql);
    for (size_t i = 0; i < k; i++) free(lists[i]);
    free(lists);
    free(nl);
    free(at);
    free(ts);
    return out;
}

static void json_str(StrBuf *sb, const char *s) {
    if (s) sb_json_string(sb, s, strlen(s));
    else sb_puts(sb, "null");
}

static void describe_index(StrBuf *sb, const Table *t, const TableKey *k, bool unique) {
    sb_puts(sb, "{\"name\": ");
    json_str(sb, k->name);
    sb_puts(sb, ", \"columns\": [");
    for (int i = 0; i < k->n; i++) {
        if (i) sb_puts(sb, ", ");
        json_str(sb, t->cols[k->cols[i]].name);
    }
    sb_printf(sb, "], \"unique\": %s}", unique ? "true" : "false");
}

static void describe_table(StrBuf *sb, Db *db, const Table *t) {
    sb_puts(sb, "{\"name\": ");
    json_str(sb, t->name);
    sb_printf(sb, ", \"rows\": %llu, \"columns\": [", (unsigned long long)store_count(db, t));
    for (int i = 0; i < t->ncols; i++) {
        const Column *c = &t->cols[i];
        sb_puts(sb, i ? ", {\"name\": " : "{\"name\": ");
        json_str(sb, c->name);
        sb_puts(sb, ", \"type\": ");
        json_str(sb, c->decl_type ? c->decl_type : "");
        sb_printf(sb, ", \"notnull\": %s, \"default\": ", c->not_null ? "true" : "false");
        json_str(sb, c->default_sql);
        sb_printf(sb, ", \"pk\": %s", col_in_pk(t, i) ? "true" : "false");
        if (c->gen_sql) {
            sb_puts(sb, ", \"generated\": ");
            json_str(sb, c->gen_sql);
            if (c->gen_model) {
                sb_puts(sb, ", \"model\": ");
                json_str(sb, c->gen_model);
            }
        }
        sb_putc(sb, '}');
    }
    sb_puts(sb, "], \"indexes\": [");
    size_t nl;
    Listed *l = table_indexes(db, t, false, &nl);
    for (size_t j = 0; j < nl; j++) {
        if (j) sb_puts(sb, ", ");
        if (l[j].k) {
            describe_index(sb, t, l[j].k, l[j].unique);
            continue;
        }
        if (l[j].x) { /* (on expressions, or partial: its text says what) */
            sb_puts(sb, "{\"name\": ");
            json_str(sb, l[j].x->name);
            sb_printf(sb, ", \"columns\": [], \"unique\": %s, \"sql\": ", l[j].x->unique ? "true" : "false");
            json_str(sb, l[j].x->sql);
            sb_putc(sb, '}');
            continue;
        }
        sb_puts(sb, "{\"name\": ");
        json_str(sb, l[j].vi.name);
        sb_puts(sb, ", \"columns\": [");
        json_str(sb, t->cols[l[j].vi.col].name);
        sb_puts(sb, "], \"unique\": false, \"vector\": true, \"metric\": ");
        json_str(sb, l[j].vi.metric);
        sb_puts(sb, ", \"method\": ");
        json_str(sb, l[j].vi.method);
        sb_putc(sb, '}');
    }
    free(l);
    sb_puts(sb, "]");
    for (size_t j = 0; j < t->triggers.len; j++) { /* (tables without: as SPEC stage 9 has it) */
        sb_puts(sb, j ? ", {\"name\": " : ", \"triggers\": [{\"name\": ");
        json_str(sb, t->triggers.items[j].name);
        sb_puts(sb, ", \"sql\": ");
        json_str(sb, t->triggers.items[j].sql);
        sb_puts(sb, j + 1 == t->triggers.len ? "}]" : "}");
    }
    for (size_t j = 0; j < t->fkeys.len; j++) {
        const ForeignKey *f = &t->fkeys.items[j];
        sb_puts(sb, j ? ", {\"columns\": [" : ", \"foreign_keys\": [{\"columns\": [");
        for (int k = 0; k < f->n; k++) sb_puts(sb, k ? ", " : ""), json_str(sb, t->cols[f->cols[k]].name);
        sb_puts(sb, "], \"table\": ");
        json_str(sb, f->parent);
        for (int k = 0; f->to && k < f->n; k++) sb_puts(sb, k ? ", " : ", \"to\": ["), json_str(sb, f->to[k]);
        sb_printf(sb, "%s, \"on_delete\": \"%s\", \"on_update\": \"%s\"%s}", f->to ? "]" : "", fk_action_name(f->on_delete), fk_action_name(f->on_update),
                  f->deferred ? ", \"deferred\": true" : "");
        if (j + 1 == t->fkeys.len) sb_putc(sb, ']');
    }
    sb_puts(sb, "}");
}

bool db_describe(Db *db, FILE *f) {
    DbError err = {0};
    if (!store_begin(db, false, 0, &err)) return false;
    StrBuf sb;
    sb_init(&sb);
    sb_puts(&sb, "{\"branch\": ");
    json_str(&sb, branch_current(db));
    sb_puts(&sb, ", \"branches\": [");
    for (size_t i = 0; i < db->branches.len; i++) {
        if (i) sb_puts(&sb, ", ");
        json_str(&sb, db->branches.items[i]->name);
    }
    sb_puts(&sb, "], \"models\": [");
    ModelList *ml = models_scan();
    for (size_t i = 0; i < ml->n; i++) {
        if (i) sb_puts(&sb, ", ");
        json_str(&sb, ml->m[i].name);
    }
    models_free(ml);
    sb_puts(&sb, "], \"tables\": [");
    size_t n = db->catalog.tables.len, it = 0, k = 0;
    Table **ts = xmalloc(sizeof(Table *) * (n + 1));
    const HmEntry *e;
    while (k < n && hm_next(&db->catalog.tables, &it, &e)) {
        if (!is_hidden_name(((const Table *)e->value)->name)) ts[k++] = e->value;
    }
    qsort(ts, k, sizeof *ts, by_seq);
    size_t shown = 0;
    for (size_t i = 0; i < k; i++) {
        if (ts[i]->view_sql) continue;
        if (shown++) sb_puts(&sb, ", ");
        describe_table(&sb, db, ts[i]);
    }
    /* views: name, columns as named, and the CREATE VIEW text */
    sb_puts(&sb, "], \"views\": [");
    shown = 0;
    for (size_t i = 0; i < k; i++) {
        const Table *v = ts[i];
        if (!v->view_sql) continue;
        if (shown++) sb_puts(&sb, ", ");
        sb_puts(&sb, "{\"name\": ");
        json_str(&sb, v->name);
        sb_puts(&sb, ", \"sql\": ");
        json_str(&sb, v->view_sql);
        sb_puts(&sb, "}");
    }
    free(ts);
    sb_puts(&sb, "]}\n");
    store_end(db);
    fputs(sb_cstr(&sb), f);
    fflush(f);
    sb_free(&sb);
    return true;
}

/* sqlite_sequence: an AUTOINCREMENT table's largest rowid ever, once it
 * had a row (read only here), in creation order. */
Table *sequence_table(Db *db) {
    Table *out = table_new("sqlite_sequence");
    table_add_column(out, "name", "");
    table_add_column(out, "seq", "");
    VEC(Table *) ts = {0};
    size_t it = 0;
    const HmEntry *e;
    while (hm_next(&db->catalog.tables, &it, &e)) {
        Table *t = e->value;
        if (t->autoinc && (t->last_rowid != 0 || t->rows.len)) vec_push(&ts, t);
    }
    if (ts.len > 1) qsort(ts.items, ts.len, sizeof *ts.items, by_seq);
    for (size_t i = 0; i < ts.len; i++) {
        Value vals[2] = {v_text(ts.items[i]->name, (uint32_t)strlen(ts.items[i]->name)), v_int(ts.items[i]->last_rowid)};
        table_insert(out, vals);
    }
    vec_free(&ts);
    return out;
}
