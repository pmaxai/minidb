/* The dump of an SQLite database (its shell's .dump, Python's iterdump())
 * runs here as it is, but for virtual tables: SQLite writes them, between
 * PRAGMA writable_schema = ON and OFF, as a row of sqlite_schema with the
 * CREATE VIRTUAL TABLE text and then their inner tables. An fts5 table's
 * rows are in t_content (id, c0, c1, …); the index itself (t_data, t_idx,
 * t_docsize, t_config) is made anew here. A table with content = 'other' is
 * filled when the pragma goes off again. (iterdump() writes the rows of t
 * itself, too, without their rowids: they go.)
 *
 * After ANALYZE a dump has rows for sqlite_stat1 (and 3, 4), too: read, and
 * not kept, as joins are planned by the tables' real sizes here. */
#include "restore.h"

#include <string.h>

#include "dml.h"
#include "fts.h"
#include "parser.h"
#include "pragma.h"

static bool same(const char *a, const char *b) { return ascii_casecmp_n(a, strlen(a), b, strlen(b)) == 0; }

/* The fts5 table that name is an inner table of, or NULL. *content: the one
 * with the text. */
static const Table *inner_of(Db *db, const char *name, bool *content) {
    static const char *const parts[] = {"_content", "_data", "_idx", "_docsize", "_config"};
    const size_t n = strlen(name);
    for (size_t i = 0; i < sizeof parts / sizeof *parts; i++) {
        const size_t k = strlen(parts[i]);
        if (n <= k || !same(name + n - k, parts[i])) continue;
        char *of = arena_strndup(&db->stmt_arena, name, n - k);
        const Table *t = catalog_find(&db->catalog, of);
        *content = i == 0;
        return t && t->fts ? t : NULL;
    }
    return NULL;
}

bool restore_create(Db *db, const CreateTable *c, Output *out, DbError *err, bool *ok) {
    bool content;
    const Table *t = pragma_restoring(db) && !c->module && !c->as_query ? inner_of(db, c->name, &content) : NULL;
    if (!t) return false;
    Delete all = {.table = arena_strndup(&db->stmt_arena, t->name, strlen(t->name)), .table_off = ERR_AT_STATEMENT};
    *ok = !content || !t->rows.len || exec_delete(db, &all, out, err);
    if (*ok) out_changes(out, 0);
    return true;
}

/* INSERT INTO sqlite_schema(type, name, tbl_name, rootpage, sql)
 * VALUES('table', …, 'CREATE VIRTUAL TABLE …'). */
static bool schema_row(Db *db, const Insert *ins, Output *out, DbError *err) {
    Value v = v_null();
    EvalCtx ctx;
    eval_ctx_for(&ctx, db, NULL, err);
    if (ins->nrows == 1 && ins->row_len == 5) {
        if (ins->lits && ins->lits[0]) v = ins->lits[0][4];
        else if (!bind_expr(ins->rows[0][4], NULL, err) || !eval_expr(&ctx, ins->rows[0][4], &v)) return false;
    }
    DbError inner = {0};
    const char *sql = v.type == VT_TEXT ? arena_strndup(&db->stmt_arena, v.u.s, v.n) : "";
    const Stmt *st = parse_statement(&db->stmt_arena, sql, strlen(sql), &inner);
    if (!st || st->kind != ST_CREATE_TABLE || !st->create->module) {
        db_error(err, "syntax_error", ins->table_off, "table sqlite_master may not be modified");
        db_error_hint(err, "only the dump of an SQLite database does, with the text of a CREATE VIRTUAL TABLE: expected CREATE, ALTER TABLE or DROP");
        return false;
    }
    if (!exec_create_table(db, st->create, sql, out, err)) {
        err->off = ins->table_off; /* (a place in the text, not in the statement) */
        const size_t had = strlen(err->hint);
        char was[sizeof err->hint];
        memcpy(was, err->hint, had + 1);
        db_error_hint(err, "%s; the table's rows come next, into %s_content(id, c0, c1, …): expected a CREATE VIRTUAL TABLE of your own and INSERT INTO it (rowid, …) SELECT * FROM %s_content",
                      was, st->create->name, st->create->name);
        return false;
    }
    const Table *t = catalog_find(&db->catalog, st->create->name);
    if (t && t->fts && t->fts->content && !*t->fts->content) {
        db_error(err, "syntax_error", ins->table_off, "a contentless fts5 table cannot be loaded from a dump: %s", st->create->name);
        db_error_hint(err, "a dump has its index only, in SQLite's own format: create it without content = '' and insert the text again");
        txn_drop_table(db, (Table *)t);
        return false;
    }
    out_changes(out, 1);
    return true;
}

bool restore_insert(Db *db, Stmt *st, Output *out, DbError *err, bool *ok) {
    Insert *ins = st->insert;
    const char *name = ins->table;
    if (ascii_casecmp_n(name, strlen(name) < 7 ? strlen(name) : 7, "sqlite_", 7) == 0) {
        if (pragma_restoring(db) && (same(name, "sqlite_schema") || same(name, "sqlite_master")) && !ins->select) {
            *ok = schema_row(db, ins, out, err);
            return true;
        }
        if (!same(name, "sqlite_stat1") && !same(name, "sqlite_stat3") && !same(name, "sqlite_stat4")) return false;
        out_changes(out, ins->select ? 0 : ins->nrows);
        return *ok = true;
    }
    bool content;
    const Table *t = pragma_restoring(db) && !ins->cols && !ins->select ? inner_of(db, name, &content) : NULL;
    if (!t) return false;
    if (!content) { /* (but for one line of t_config) */
        *ok = true;
        for (int r = 0; r < ins->nrows && ins->row_len == 2 && *ok; r++) {
            const Value *v = ins->lits ? ins->lits[r] : NULL;
            const bool rank = v && v[0].type == VT_TEXT && v[0].n == 4 && memcmp(v[0].u.s, "rank", 4) == 0;
            if (rank) *ok = fts_set_rank(db, t, v[1], ins->table_off, err);
        }
        if (*ok) out_changes(out, ins->nrows);
        return true;
    }
    ins->table = t->name;
    ins->ncols = 1 + t->ncols;
    ins->cols = arena_alloc(&db->stmt_arena, sizeof *ins->cols * (size_t)ins->ncols);
    ins->col_offs = arena_alloc(&db->stmt_arena, sizeof *ins->col_offs * (size_t)ins->ncols);
    ins->cols[0] = "rowid";
    for (int i = 0; i < t->ncols; i++) ins->cols[i + 1] = arena_strndup(&db->stmt_arena, t->cols[i].name, strlen(t->cols[i].name));
    for (int i = 0; i < ins->ncols; i++) ins->col_offs[i] = ins->table_off;
    *ok = exec_insert(db, st, out, err);
    return true;
}

bool restore_end(Db *db, DbError *err) {
    VEC(const char *) names = {0};
    size_t it = 0;
    const HmEntry *e;
    while (hm_next(&db->catalog.tables, &it, &e)) {
        const Table *t = e->value;
        if (t->seq >= db->restore_from && t->fts && t->fts->content && *t->fts->content) vec_push(&names, arena_strndup(&db->stmt_arena, t->name, strlen(t->name)));
    }
    bool ok = true;
    for (size_t i = 0; i < names.len && ok; i++) ok = fts_rebuild(db, names.items[i], err);
    vec_free(&names);
    return ok;
}
