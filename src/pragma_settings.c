/* PRAGMAs that programs written for SQLite set or ask when they open a
 * database. user_version and application_id are kept in the database, one
 * number each (transactions, branches and other connections see them as any
 * row: they are rows, of a table that nothing lists); query_only holds for
 * the session; the others are remembered for the session and answered as
 * SQLite answers them, but change nothing here. */
#include <stdlib.h>
#include <string.h>

#include "dml.h"
#include "exec_int.h"
#include "parser.h"
#include "pragma.h"
#include "restore.h"
#include "store.h"

typedef struct Setting {
    const char *name, *column;
    int64_t first;            /* until it is set */
    const char *const *words; /* the values 0, 1, … by name (NULL: numbers, or on and off) */
    enum { SETS, SHOWS, FIXED, STORED } how; /* setting it answers nothing, the value; does nothing; writes to the database */
    bool named; /* answered by name */
} Setting;

static const char *const journal_words[] = {"delete", "truncate", "persist", "memory", "wal", "off", NULL};
static const char *const sync_words[] = {"off", "normal", "full", "extra", NULL};
static const char *const temp_words[] = {"default", "file", "memory", NULL};
static const char *const lock_words[] = {"normal", "exclusive", NULL};
static const char *const delete_words[] = {"off", "on", "fast", NULL};

enum { USER_VERSION, APPLICATION_ID, QUERY_ONLY, JOURNAL_MODE, WRITABLE_SCHEMA };
static const Setting settings[] = {
    [USER_VERSION] = {"user_version", "user_version", 0, NULL, STORED, false},
    [APPLICATION_ID] = {"application_id", "application_id", 0, NULL, STORED, false},
    [QUERY_ONLY] = {"query_only", "query_only", 0, NULL, SETS, false},
    [JOURNAL_MODE] = {"journal_mode", "journal_mode", 0, journal_words, SHOWS, true},
    [WRITABLE_SCHEMA] = {"writable_schema", "writable_schema", 0, NULL, SETS, false}, /* (dumps: restore.c) */
    {"synchronous", "synchronous", 2, sync_words, SETS, false},
    {"cache_size", "cache_size", -2000, NULL, SETS, false},
    {"busy_timeout", "timeout", 0, NULL, SHOWS, false},
    {"temp_store", "temp_store", 0, temp_words, SETS, false},
    {"locking_mode", "locking_mode", 0, lock_words, SHOWS, true},
    {"secure_delete", "secure_delete", 0, delete_words, SHOWS, false},
    {"wal_autocheckpoint", "wal_autocheckpoint", 1000, NULL, SHOWS, false},
    {"journal_size_limit", "journal_size_limit", -1, NULL, SHOWS, false},
    {"mmap_size", "mmap_size", 0, NULL, SHOWS, false},
    {"cache_spill", "cache_spill", 1, NULL, SETS, false},
    {"threads", "threads", 0, NULL, SHOWS, false},
    {"analysis_limit", "analysis_limit", 0, NULL, SHOWS, false},
    {"automatic_index", "automatic_index", 1, NULL, SETS, false},
    {"trusted_schema", "trusted_schema", 1, NULL, SETS, false},
    {"read_uncommitted", "read_uncommitted", 0, NULL, SETS, false},
    {"recursive_triggers", "recursive_triggers", 0, NULL, FIXED, false},
    {"auto_vacuum", "auto_vacuum", 0, NULL, FIXED, false},
    {"page_size", "page_size", 4096, NULL, FIXED, false},
    {"freelist_count", "freelist_count", 0, NULL, FIXED, false},
    {"legacy_alter_table", "legacy_alter_table", 0, NULL, FIXED, false},
    {"ignore_check_constraints", "ignore_check_constraints", 0, NULL, FIXED, false},
};
#define NSETTINGS ((int)(sizeof settings / sizeof *settings))
_Static_assert(sizeof settings / sizeof *settings <= (size_t)SETTINGS_MOST, "Db.settings has room for all");

static int setting_of(const PragmaStmt *pr) {
    const size_t n = strlen(pr->name);
    for (int i = 0; i < NSETTINGS; i++) {
        if (ascii_casecmp_n(pr->name, n, settings[i].name, strlen(settings[i].name)) == 0) return i;
    }
    return -1;
}

bool pragma_stored(const PragmaStmt *pr) {
    const int i = setting_of(pr);
    return i >= 0 && settings[i].how == STORED;
}

bool pragma_stores(const PragmaStmt *pr) { return pr->has_value && (pragma_stored(pr) || setting_of(pr) == WRITABLE_SCHEMA); } /* (its end: restore_end) */

bool pragma_query_only(const Db *db) { return db->settings[QUERY_ONLY].v != 0; }

bool pragma_restoring(const Db *db) { return db->settings[WRITABLE_SCHEMA].v != 0; }

/* A leading whole number, 0 without one or beyond 32 bits (as SQLite). */
static int64_t number(const char *s) {
    char *end;
    const long long v = strtoll(s, &end, s[0] == '0' && (s[1] | 32) == 'x' ? 16 : 10);
    return v > INT32_MAX || v < INT32_MIN ? 0 : v;
}

/* The value in the statement; false if it names nothing that i can be. */
static bool value_of(Db *db, const PragmaStmt *pr, const Setting *s, int64_t *out, DbError *err) {
    const char *text = pr->name_value;
    if (!pr->is_name) {
        EvalCtx ctx = {.arena = &db->stmt_arena, .err = err};
        Value v;
        if (!bind_expr(pr->value, NULL, err) || !eval_expr(&ctx, pr->value, &v)) return false;
        if (v.type == VT_INT || v.type == VT_REAL) {
            *out = v.type == VT_INT ? v.u.i : (int64_t)v.u.r;
            if (s->how == STORED && (*out > INT32_MAX || *out < INT32_MIN)) *out = 0;
            return true;
        }
        text = v.type == VT_TEXT ? arena_strndup(&db->stmt_arena, v.u.s, v.n) : "";
    }
    const size_t n = strlen(text);
    for (int i = 0; s->words && s->words[i]; i++) {
        if (ascii_casecmp_n(text, n, s->words[i], strlen(s->words[i])) == 0) {
            *out = i;
            return true;
        }
    }
    static const char *const on[] = {"on", "yes", "true"};
    for (int i = 0; i < 3 && s->how != STORED; i++) {
        if (ascii_casecmp_n(text, n, on[i], strlen(on[i])) == 0) {
            *out = 1;
            return true;
        }
    }
    *out = number(text);
    return !s->words || (text[0] >= '0' && text[0] <= '9');
}

/* ---- user_version, application_id ---- */

#define STORE HIDDEN_NAME "settings"

static int64_t stored(Db *db, int i) {
    const Table *t = db_table(db, STORE);
    return t && (size_t)i < t->rows.len ? t->rows.items[i]->vals[0].u.i : 0;
}

static bool store(Db *db, int i, int64_t v, DbError *err) {
    if (!db_table(db, STORE)) {
        Table *t = catalog_create(&db->catalog, STORE);
        txn_mark_new(db, t);
        table_add_column(t, "value", "INT");
        for (int k = USER_VERSION; k <= APPLICATION_ID; k++) {
            const Value first = v_int(k == i ? v : 0);
            table_insert(t, &first);
        }
        return true;
    }
    const char *cols[] = {"value"};
    uint32_t offs[] = {ERR_AT_STATEMENT};
    Arena *a = &db->stmt_arena;
    Expr *value = arena_alloc(a, sizeof *value), *id = arena_alloc(a, sizeof *id), *at = arena_alloc(a, sizeof *at), *where = arena_alloc(a, sizeof *where);
    *value = (Expr){.kind = EX_LITERAL, .lit = v_int(v)};
    *id = (Expr){.kind = EX_COLUMN, .name = "rowid"};
    *at = (Expr){.kind = EX_LITERAL, .lit = v_int(i + 1)};
    *where = (Expr){.kind = EX_BINARY, .op = OP_EQ, .a = id, .b = at};
    Update u = {.table = STORE, .cols = cols, .col_offs = offs, .exprs = &value, .n = 1, .where = where};
    Output none;
    out_init(&none, NULL, true);
    const bool ok = update_rows(db, &u, ERR_AT_STATEMENT, &none, err);
    out_free(&none);
    return ok;
}

/* ---- the statement ---- */

static void answer(Output *out, const Setting *s, int64_t v) {
    out_begin_rows(out, 1, &s->column);
    Value x = v_int(v);
    if (s->named && v >= 0 && v < 6) x = v_text(s->words[v], (uint32_t)strlen(s->words[v]));
    out_row(out, &x);
    out_end_rows(out);
}

bool pragma_setting(Db *db, const PragmaStmt *pr, Output *out, DbError *err, bool *known) {
    const size_t nl = strlen(pr->name);
    if (ascii_casecmp_n(pr->name, nl, "wal_checkpoint", 14) == 0) { /* (every commit is in the file) */
        static const char *const names[] = {"busy", "log", "checkpointed"};
        const Value row[] = {v_int(0), v_int(-1), v_int(-1)};
        out_begin_rows(out, 3, names);
        out_row(out, row);
        out_end_rows(out);
        return *known = true;
    }
    const int i = setting_of(pr);
    *known = i >= 0;
    if (i < 0) return true;
    const Setting *s = &settings[i];
    SessionSetting *own = &db->settings[i];
    if (pr->has_value && s->how != FIXED) {
        int64_t v;
        if (value_of(db, pr, s, &v, err)) {
            if (s->how == STORED && !store(db, i, v, err)) return false;
            const bool ends = i == WRITABLE_SCHEMA && own->v && !v;
            *own = (SessionSetting){v, true};
            if (i == WRITABLE_SCHEMA && v) db->restore_from = catalog_next_seq();
            if (ends && !restore_end(db, err)) return false;
        } else if (err->set) {
            return false;
        }
        if (s->how != SHOWS) {
            out_changes(out, 0);
            return true;
        }
    } else if (pr->has_value) {
        out_changes(out, 0);
        return true;
    }
    int64_t v = s->how == STORED ? stored(db, i) : own->set ? own->v : s->first;
    if (i == JOURNAL_MODE && !db->pager) v = 3; /* memory */
    answer(out, s, v);
    return true;
}
