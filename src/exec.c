#include "exec.h"
#include "commits.h"
#include "dml.h"
#include "cacheset.h"
#include "colcache.h"
#include "cold.h"
#include "cold_write.h"
#include "colindex.h"
#include "embed.h"
#include "func_json.h"
#include "datetime.h"
#include "hub.h"
#include "fts_file.h"
#include "fts_index.h"
#include "filenear.h"
#include "ivf_file.h"
#include "pager.h"
#include "parser.h"
#include "pragma.h"
#include "prep.h"
#include "reader.h"
#include "store.h"
#include "temp.h"
#include "restore.h"
#include "fkey.h"
#include "trigger.h"

#include <poll.h>
#include <stdarg.h>
#include <string.h>
#include <time.h>

Db *db_open(const char *path, char *errbuf, size_t errlen) {
    Db *db = xcalloc(1, sizeof(Db));
    db->path = path ? xstrndup(path, strlen(path)) : NULL;
    catalog_init(&db->catalog);
    hm_init(&db->vindexes, true);
    arena_init(&db->stmt_arena, 64 * 1024);
    arena_init(&db->run_arena, 64 * 1024);
    arena_init(&db->term_arena, 4 * 1024);
    arena_alloc_raw(&db->term_arena, 16); /* (so that a block stays) */
    branch_init(db);
    if (path && !store_open(db, errbuf, errlen)) {
        db_close(db);
        return NULL;
    }
    return db;
}

Db *db_open_failed(const char *why) {
    char none[1];
    Db *db = db_open(NULL, none, sizeof none);
    if (!db) return NULL;
    db->open_error = xstrndup(why, strlen(why)); /* (names the file) */
    return db;
}

void plan_note(Db *db, const char *fmt, ...) {
    if (!db || !db->plan) return;
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    for (size_t i = 0; i < db->plan->len; i++) {
        if (strcmp(db->plan->items[i], buf) == 0) return; /* a subquery run again */
    }
    vec_push(db->plan, arena_strndup(&db->stmt_arena, buf, strlen(buf)));
}

/* EXPLAIN QUERY PLAN: a SELECT runs with its rows thrown away while the
 * access paths it takes are noted; the answer is SQLite's shape (id,
 * parent, notused, detail). Other statements are not run. */
static bool exec_explain(Db *db, Stmt *st, Output *out, DbError *err) {
    VEC(const char *) plan = {0};
    bool ok = true;
    if (st->kind == ST_SELECT) {
        Output scratch;
        out_init(&scratch, NULL, true);
        db->plan = (void *)&plan;
        ok = exec_select(db, st->select, &scratch, err);
        db->plan = NULL;
        out_free(&scratch);
    } else {
        vec_push(&plan, "only SELECT statements are planned; this one was not run");
    }
    if (ok) {
        static const char *const names[] = {"id", "parent", "notused", "detail"};
        out_begin_rows(out, 4, names);
        for (size_t i = 0; i < plan.len; i++) {
            Value row[4] = {v_int((int64_t)i + 2), v_int(0), v_int(0),
                            v_text(plan.items[i], (uint32_t)strlen(plan.items[i]))};
            out_row(out, row);
        }
        out_end_rows(out);
    }
    vec_free(&plan);
    return ok;
}

/* Statement end: tables whose rows left rowid order get it back. */
void db_sort_tables(Db *db) {
    size_t it = 0;
    const HmEntry *e;
    while (hm_next(&db->catalog.tables, &it, &e)) table_sort_rows(e->value);
}

/* Does the expression tree read no table (no subquery)? */
static bool expr_table_free(const Expr *e) {
    if (!e) return true;
    if (e->sub || e->kind == EX_SUBQUERY || e->kind == EX_EXISTS) return false;
    if (!expr_table_free(e->a) || !expr_table_free(e->b) || !expr_table_free(e->c)) return false;
    for (int i = 0; i < e->nargs; i++) {
        if (!expr_table_free(e->args[i])) return false;
    }
    return !e->win; /* (a window needs rows anyway) */
}

/* A SELECT that reads no table at all (no FROM, CTE or subquery anywhere,
 * e.g. SELECT embed('…')): it can run before the file's tables are read. */
static bool select_table_free(const Select *s) {
    for (; s; s = s->next) {
        if (s->nfrom || s->nctes || s->compound || s->ngroup || s->having || s->nwin) return false;
        for (int i = 0; i < s->ncols; i++) {
            if (!expr_table_free(s->cols[i].e)) return false;
        }
        for (int i = 0; i < s->norder; i++) {
            if (!expr_table_free(s->order[i].e)) return false;
        }
        for (int r = 0; r < s->nvalues; r++) {
            for (int c = 0; c < s->values_len; c++) {
                if (!expr_table_free(s->values[r][c])) return false;
            }
        }
        if (!expr_table_free(s->where) || !expr_table_free(s->limit) || !expr_table_free(s->offset)) return false;
    }
    return true;
}

/* In the AND chain w: `col = integer` (either side) on the FROM table. */
static bool point_key(const Expr *w, const FromItem *f, const char **col, int64_t *key) {
    if (!w) return false;
    if (w->kind == EX_BINARY && w->op == OP_AND) return point_key(w->a, f, col, key) || point_key(w->b, f, col, key);
    if (w->kind != EX_BINARY || w->op != OP_EQ) return false;
    for (int side = 0; side < 2; side++) {
        const Expr *c = side ? w->b : w->a, *k = side ? w->a : w->b;
        if (c->kind != EX_COLUMN || k->kind != EX_LITERAL || k->lit.type != VT_INT) continue;
        const char *q = c->table, *as = f->alias ? f->alias : f->name;
        if (q && ascii_casecmp_n(q, strlen(q), as, strlen(as)) != 0) continue;
        *col = c->name;
        *key = k->lit.u.i;
        return true;
    }
    return false;
}

/* SELECT … FROM t WHERE <rowid or INTEGER PRIMARY KEY> = integer [AND …]
 * on a table whose rows are not in memory: answered from that one row
 * (store_point: one B-tree descent) instead of reading the whole table
 * first, as SQLite reads only the pages it needs. WHERE still runs on the
 * row. A table looked up often is read after all: a descent costs about
 * as much as reading a dozen rows in passing. */
static bool point_select(Db *db, Stmt *st, Output *out, DbError *err, bool *ok) {
    if (st->kind != ST_SELECT || st->explain || st->nctes || !db->pager) return false;
    Select *s = st->select;
    if (s->next || s->compound || s->nctes || s->nfrom != 1 || s->ngroup || s->having || s->nwin || s->nvalues) {
        return false;
    }
    const FromItem *f = &s->from[0];
    if (f->is_func || f->sub || !f->name) return false;
    Table *t = catalog_find(&db->catalog, f->name);
    if (!t || !table_cold(t) || t->part || t->fts || t->view_sql) return false;
    for (int i = 0; i < s->ncols; i++) {
        if (!expr_table_free(s->cols[i].e)) return false;
    }
    for (int i = 0; i < s->norder; i++) {
        if (!expr_table_free(s->order[i].e)) return false;
    }
    if (!expr_table_free(s->where) || !expr_table_free(s->limit) || !expr_table_free(s->offset)) return false;
    const char *col;
    int64_t key;
    if (!point_key(s->where, f, &col, &key)) return false;
    int c = table_find_column(t, col);
    if (!((c >= 0 && c == t->ipk) || (c < 0 && names_rowid(t, col)))) return false;
    if (!cold_charge(t, 16)) return false;
    Table *one = store_point(db, t, key);
    if (!one) {
        *ok = false;
        return true;
    }
    catalog_put(&db->catalog, one);
    *ok = exec_select(db, s, out, err);
    catalog_put(&db->catalog, t);
    if (!*ok && !err->set) db_error(err, "internal_error", st->off, "statement failed");
    return true;
}

void db_set_left(Db *db, InputLeft (*left)(void *ud), void *ud) {
    db->left = left;
    db->left_ud = ud;
}

void db_done(Db *db) {
    if (db->index_built && !db->in_txn) store_save_indexes(db, NULL, NULL);
}

/* Input has come (ud: the struct pollfd). */
static bool input_waits(void *ud) { return poll(ud, 1, 0) != 0; }

/* Area first_use, method ahead: the column copies of the large tables that
 * are in memory, for the statements to come. False: input came first. */
static bool copies_ahead(Db *db, bool (*stop)(void *), void *ud) {
    enum { MIN_ROWS = 32768 }; /* (fewer are copied by their first statement in a millisecond) */
    const HmEntry *e;
    for (size_t it = 0; hm_next(&db->catalog.tables, &it, &e);) {
        Table *t = e->value;
        if (t->rows.len < MIN_ROWS || table_cold(t) || t->partial || t->part || t->origin || t->stream || t->fts || t->view_sql) continue;
        if (!colcache_ahead(t, stop, ud)) return false;
    }
    return true;
}

void db_idle(Db *db, int fd) {
    enum { MOMENT = 100 }; /* ms */
    store_idle(db);
    const bool copies = db->copies_at != db->total_changes && !db->hub && !db->reader && first_use_ahead();
    if (!db->behind && !db->index_built && !copies) return;
    if (db->hub) hub_settle(db);
    struct pollfd p = {.fd = fd, .events = POLLIN};
#ifdef __linux__
    { /* (experiment, proposals/input_wait-light.md: this wait in steps too) */
        static long step_us = -1;
        if (step_us < 0) step_us = getenv("MINIDB_INPUT_WAIT_US") ? atol(getenv("MINIDB_INPUT_WAIT_US")) : 0;
        if (step_us > 0) {
            struct timespec t0, t;
            clock_gettime(CLOCK_MONOTONIC, &t0);
            for (;;) {
                const struct timespec to = {.tv_sec = 0, .tv_nsec = step_us * 1000};
                if (ppoll(&p, 1, &to, NULL) != 0) return;
                clock_gettime(CLOCK_MONOTONIC, &t);
                if ((t.tv_sec - t0.tv_sec) * 1000L + (t.tv_nsec - t0.tv_nsec) / 1000000 >= MOMENT) break;
            }
        } else if (poll(&p, 1, MOMENT) != 0) return;
    }
#else
    if (poll(&p, 1, MOMENT) != 0) return;
#endif
    if (db->behind) vectors_idle(db, input_waits, &p);
    if (db->index_built && !db->in_txn && poll(&p, 1, 0) == 0) store_save_indexes(db, input_waits, &p);
    if (copies && !db->in_txn && poll(&p, 1, 0) == 0) {
        const int64_t at = db->total_changes;
        const bool done = copies_ahead(db, input_waits, &p);
        if (done) db->copies_at = at;
        const char *trace = getenv("MINIDB_FIRST_USE_TRACE");
        if (trace && *trace == '1') fprintf(stderr, "minidb: first_use ahead: column copies %s\n", done ? "made" : "left for later: input came");
    }
}

void db_close(Db *db) {
    if (!db) return;
    bool shared = db->hub != NULL || db->reader; /* (the models stay for the other sessions) */
    txn_end(db, false); /* input ended inside a transaction */
    vec_free(&db->savepoints);
    json_free_marks();
    store_close(db);
    vindex_free_all(db);
    vec_free(&db->temps);
    vec_free(&db->ctes);
    trig_free(db);
    fk_free(db);
    catalog_free(&db->catalog);
    if (db->point) table_free(db->point);
    cold_free(db);
    ivf_file_free(db->ivf_file);
    file_nears_free(db->nears);
    fts_file_free(db->fts_file);
    row_bulk_end(&db->bulk);
    flags_free(&db->flags);
    free(db->loaded);
    free(db->behind);
    branch_free_all(db);
    arena_free(&db->stmt_arena);
    arena_free(&db->run_arena);
    arena_free(&db->term_arena);
    commits_free(db);
    free(db->path);
    free(db->open_error);
    free(db);
    if (!shared) embed_shutdown();
}

void db_may_defer(Db *db) { db->may_defer = db->hub != NULL; }

/* ---- sessions that only read ---- */

Db *db_reader_open(void) {
    char none[1];
    Db *db = db_open(NULL, none, sizeof none);
    if (db) db->reader = true;
    return db;
}

bool db_serial_only(Db *db, DbError *err, uint32_t off) {
    if (!db || !db->reader) return false;
    db->need_serial = true;
    db_error(err, "internal_error", off, "statement must run alone");
    return true;
}

bool db_reader_fresh(const Db *m) { return !m->pager || !pager_newer(m->pager, m->view.gen); }

bool db_reader_ok(const Db *m) {
    if (m->hub || m->in_txn || m->open_error || m->branch_gone || m->load_failed || m->colds.len) return false;
    if (m->group.open) return false; /* (changes that wait for their commit: commits.h) */
    return store_all_ready(m);
}

static void *reader_table(void *t, void *ud) {
    (void)ud;
    return table_ref(t);
}

void db_reader_attach(Db *r, Db *m) {
    /* (copies that are walked in the same order: lists of names in hints,
     * the first vector index that fits a search) */
    hm_copy(&r->catalog.tables, &m->catalog.tables, reader_table, NULL);
    vindex_free_all(r);
    vindex_map_copy_same(&r->vindexes, &m->vindexes);
    r->last_insert_rowid = m->last_insert_rowid;
    r->last_changes = m->last_changes;
    r->total_changes = m->total_changes;
    if (!m->in_txn) fk_transaction_end(m); /* (as after its own queries: execute) */
}

void db_reader_detach(Db *r, Db *m) {
    catalog_free(&r->catalog);
    catalog_init(&r->catalog);
    vindex_free_all(r);
    hm_init(&r->vindexes, true);
    if (r->index_built) m->index_built = true; /* (stored when there is time: db_idle) */
    r->index_built = false;
}

bool db_in_transaction(const Db *db) {
    return db->in_txn;
}

/* Does the statement change data, the schema or the branches? */
static bool stmt_writes(const Stmt *st) {
    if (st->explain) return false;
    switch (st->kind) {
    case ST_INSERT:
    case ST_UPDATE:
    case ST_DELETE:
    case ST_CREATE_TABLE:
    case ST_DROP_TABLE:
    case ST_ALTER_TABLE:
    case ST_CREATE_INDEX:
    case ST_CREATE_VECTOR_INDEX:
    case ST_DROP_INDEX:
    case ST_CREATE_VIEW:
    case ST_DROP_VIEW:
    case ST_CREATE_TRIGGER:
    case ST_DROP_TRIGGER:
    case ST_CREATE_BRANCH:
    case ST_DROP_BRANCH: return true;
    case ST_PRAGMA: return pragma_is_check(st->pragma) || pragma_stores(st->pragma); /* (nobody commits while pages are counted) */
    default: return false;
    }
}

/* Does it need the committed state of the file at all? In a transaction
 * the first statement of any kind fixes the state the others see. */
static bool stmt_reads(const Db *db, const Stmt *st) {
    switch (st->kind) {
    case ST_PRAGMA: return pragma_reads(st->pragma);
    case ST_BEGIN:
    case ST_COMMIT:
    case ST_ROLLBACK:
    case ST_RELEASE:
    case ST_ROLLBACK_TO: return false;
    case ST_SAVEPOINT: return db->in_txn;
    case ST_SELECT: return db->in_txn || st->nctes || !select_table_free(st->select);
    default: return true;
    }
}

static void file_damaged(DbError *err, uint32_t off) {
    memset(err, 0, sizeof *err);
    db_error(err, "internal_error", off, "cannot read the database file: database file is corrupt");
}

/* Brings the session to the state of the file the statement works on, as
 * the writer if it changes more than TEMP objects (*writes: as it seemed
 * before). */
static bool begin_for(Db *db, const Stmt *st, bool *writes, DbError *err) {
    if (db->open_error) {
        db_error(err, "internal_error", st->off, "%s", db->open_error);
        db_error_hint(err, "the file must be a minidb database, or a new path to create one; nothing was changed");
        return false;
    }
    if (!stmt_reads(db, st)) return true;
    if (!store_begin(db, *writes, st->off, err)) return false;
    if (!*writes && stmt_writes(st) && !temp_only(db, st)) { /* (another session's table has the name now) */
        *writes = true;
        if (!store_begin(db, true, st->off, err)) return false;
    }
    if (!db->branch_gone || st->kind == ST_USE_BRANCH) return true;
    db_error(err, "no_such_branch", st->off, "the current branch was dropped by another process");
    db_error_hint(err, "USE BRANCH main (or another branch) first");
    return false;
}

void db_prepare_check(Db *db, const char *text, size_t len, Output *out) {
    DbError err = {0};
    Params any = {.all_null = true};
    Stmt *st = parse_statement_params(&db->stmt_arena, text, len, &any, &err);
    bool ok = st != NULL;
    if (!st && !err.set) {
        db_error(&err, "syntax_error", 0, "the request holds no statement");
        db_error_hint(&err, "expected one SQL statement in \"sql\"");
    }
    bool writes = st && stmt_writes(st) && !temp_only(db, st);
    if (st) ok = begin_for(db, st, &writes, &err);
    if (ok && st->kind == ST_SELECT) {
        ctes_push(db, st->ctes, st->nctes, NULL);
        Output scratch;
        out_init(&scratch, NULL, true);
        db->dry++;
        ok = exec_select(db, st->select, &scratch, &err);
        db->dry--;
        out_free(&scratch);
    } else if (ok && (st->kind == ST_INSERT || st->kind == ST_UPDATE || st->kind == ST_DELETE)) {
        const char *name = st->kind == ST_INSERT ? st->insert->table
                           : st->kind == ST_UPDATE ? st->update->table
                                                   : st->del->table;
        uint32_t off = st->kind == ST_INSERT ? st->insert->table_off
                       : st->kind == ST_UPDATE ? st->update->table_off
                                               : st->del->table_off;
        if (!catalog_find(&db->catalog, name)) {
            db_error(&err, "no_such_table", off, "no such table: %s", name);
            table_list_hint(db, &err, name);
            ok = false;
        }
    }
    if (db->load_failed && !ok) file_damaged(&err, st ? st->off : 0);
    db->load_failed = false;
    store_end(db);
    if (ok) {
        out_ok(out);
    } else {
        if (!err.set) db_error(&err, "internal_error", 0, "statement failed");
        if (err.off == ERR_AT_STATEMENT) err.off = st ? st->off : 0;
        db_error_dialect_hint(&err, text, len, 0);
        db_error_default_hint(&err);
        out_discard(out);
        int l, c;
        text_position(text, err.off <= len ? err.off : len, 1, 1, &l, &c);
        out_error(out, &err, l, c);
    }
    out_flush(out);
    for (size_t i = 0; i < db->temps.len; i++) table_free(db->temps.items[i]);
    db->temps.len = 0;
    sub_groups_free(db);
    db->ctes.len = 0;
    cold_end(db);
    cache_end();
    arena_reset(&db->stmt_arena);
    db->xpaths = NULL;
}

/* Was it a row's value that failed, not the statement's text? */
static bool while_running(const DbError *err) {
    static const char *const others[] = {"datatype mismatch", "integer overflow", "malformed JSON", "string or blob too big", "JSON cannot hold BLOB values",
                                         "ESCAPE expression must be a single character"};
    static const char *const before[] = {"no_such_table", "no_such_column", "syntax_error"}; /* (what a trigger names is not there …) */
    if (err->ran || is_constraint_error(err) || strcmp(err->code, "vector_dimension_mismatch") == 0) return true;
    for (size_t i = 0; i < sizeof others / sizeof others[0]; i++) {
        if (strcmp(err->message, others[i]) == 0) return true;
    }
    for (size_t i = 0; i < sizeof before / sizeof before[0]; i++) {
        if (strcmp(err->code, before[i]) == 0) return false;
    }
    return err->off == ERR_AT_STATEMENT;
}

/* INSERT, UPDATE, DELETE; with RETURNING, the changed rows are kept and
 * returned as rows instead of the count. */
static bool exec_dml(Db *db, Stmt *st, Output *out, DbError *err) {
    RetRows rr = {0};
    Output scratch;
    Output *o = out;
    const char *table = st->kind == ST_INSERT ? st->insert->table : st->kind == ST_UPDATE ? st->update->table : st->del->table;
    const char schema = st->kind == ST_INSERT ? st->insert->schema : st->kind == ST_UPDATE ? st->update->schema : st->del->schema;
    bool undo = false, restored; /* RETURNING may fail when the changes are made */
    if (st->kind == ST_INSERT && restore_insert(db, st, out, err, &restored)) return restored;
    const bool counts = sequence_open(db, table, schema);
    if (st->nret) {
        if (!returning_check(db, st, table, err)) {
            if (counts) sequence_close(db, false);
            return false;
        }
        undo = returning_may_fail(st);
        if (undo) txn_stmt_begin(db);
        db->ret = &rr;
        out_init(&scratch, NULL, true);
        o = &scratch;
    }
    o->changes = 0;
    bool ok = st->kind == ST_INSERT   ? exec_insert(db, st, o, err)
              : st->kind == ST_UPDATE ? exec_update(db, st->update, st->off, o, err)
                                      : exec_delete(db, st->del, o, err);
    const long long changes = o->changes;
    if (st->nret) {
        db->ret = NULL;
        out_free(&scratch);
        if (ok) ok = returning_emit(db, st, table, &rr, out, err);
        ret_free(&rr);
        if (undo) txn_stmt_end(db, ok || db->partial);
    }
    /* changes(), total_changes(): a statement failing while it ran (a
     * constraint) leaves 0 or what OR FAIL kept, one refused before it ran
     * leaves them */
    const bool stay = ok || db->partial;
    if (counts) sequence_close(db, stay);
    if (stay || while_running(err)) db->last_changes = stay ? changes : 0;
    if (stay) db->total_changes += changes;
    return ok;
}

/* Runs st, or the statement in text. */
static void execute(Db *db, Stmt *st, const char *text, size_t len, int line, int col, const Params *params,
                    Output *out) {
    if (db->hub) hub_statement(db, true);
    DbError err = {0};
    db->runs++;
    datetime_statement_start();
    json_statement_start();
    bool commit_failed = false;
    if (!st) st = parse_statement_params(&db->stmt_arena, text, len, params, &err);
    uint32_t stmt_start = st ? st->off : 0;
    if (db->reader && st && (st->kind != ST_SELECT || st->explain)) db->need_serial = true, st = NULL;
    commits_enter(db, st, out);
    bool ok = false, put_off = false;
    bool writes = st && stmt_writes(st);
    if (writes && pragma_query_only(db) && !(st->kind == ST_PRAGMA && pragma_is_check(st->pragma))) {
        db_error(&err, "read_only", st->off, "attempt to write a readonly database");
        db_error_hint(&err, "PRAGMA query_only = 0 lets this session write again");
        st = NULL;
        writes = false;
    }
    if (writes && temp_only(db, st)) { /* (from here on it means: something of the file) */
        writes = false;
        db->temp_used = true;
    }
    if (st && st->kind != ST_SELECT && st->kind != ST_INSERT && st->kind != ST_UPDATE && st->kind != ST_DELETE) db->ddl++;
    const bool reads = st && stmt_reads(db, st);
    const bool waits = writes && db->pager && !(db->in_txn && db->locked) && !db->group.open;
    if (waits) out_sync(out); /* (it may wait for the write lock) */
    if (st && !begin_for(db, st, &writes, &err)) st = NULL;
    if (st && keyed_select(db, st, out)) st = NULL, ok = out->brief = true;
    else if (!out->streak) out_sync(out);
    if (st && point_select(db, st, out, &err, &ok)) st = NULL; /* answered from one row */
    bool rows_change = writes && st && st->kind != ST_CREATE_BRANCH && st->kind != ST_DROP_BRANCH && !(st->kind == ST_PRAGMA && !pragma_stores(st->pragma));
    if (rows_change && db->hub && !db->in_txn) hub_implicit(db);
    if (st && st->explain) {
        ctes_push(db, st->ctes, st->nctes, NULL);
        ok = exec_explain(db, st, out, &err);
        if (!ok && !err.set) db_error(&err, "internal_error", st->off, "statement failed");
        st = NULL; /* nothing to commit */
    }
    Table *cold = st && writes ? cold_write_begin(db, st, false) : NULL;
    if (st) {
        ctes_push(db, st->ctes, st->nctes, NULL);
        switch (st->kind) {
        case ST_SELECT: ok = exec_select(db, st->select, out, &err); break;
        case ST_CREATE_TABLE: if (!restore_create(db, st->create, out, &err, &ok)) ok = exec_create_table(db, st->create, text, out, &err); break;
        case ST_DROP_TABLE: ok = exec_drop_table(db, st->drop, out, &err); break;
        case ST_INSERT:
        case ST_UPDATE:
        case ST_DELETE: ok = exec_dml(db, st, out, &err); break;
        case ST_BEGIN:
        case ST_COMMIT:
        case ST_ROLLBACK: ok = exec_txn(db, st->kind, st->off, out, &err); break;
        case ST_ALTER_TABLE: ok = exec_alter_table(db, st->alter, text, out, &err); break;
        case ST_CREATE_INDEX: ok = exec_create_index(db, st->index, out, &err); break;
        case ST_CREATE_VECTOR_INDEX: ok = exec_create_vector_index(db, st->vindex, out, &err); break;
        case ST_DROP_INDEX: ok = exec_drop_index(db, st->drop_index, out, &err); break;
        case ST_CREATE_BRANCH:
        case ST_USE_BRANCH:
        case ST_DROP_BRANCH: ok = exec_branch(db, st, out, &err); break;
        case ST_PRAGMA: ok = exec_pragma(db, st->pragma, out, &err); break;
        case ST_CREATE_VIEW: ok = exec_create_view(db, st, text, len, out, &err); break;
        case ST_DROP_VIEW: ok = exec_drop_view(db, st, out, &err); break;
        case ST_CREATE_TRIGGER: ok = exec_create_trigger(db, st, text, out, &err); break;
        case ST_DROP_TRIGGER: ok = exec_drop_trigger(db, st, out, &err); break;
        case ST_SAVEPOINT:
        case ST_RELEASE:
        case ST_ROLLBACK_TO: ok = exec_savepoint(db, st, out, &err); break;
        }
        if (!ok && !err.set) db_error(&err, "internal_error", st->off, "statement failed");
        if (!ok && db->in_txn && db->failed == OC_ROLLBACK) txn_end(db, false); /* the whole transaction goes */
        db->failed = OC_NONE;
        bool partial = !ok && db->partial; /* OR FAIL: changes before the failing row stay */
        db->partial = false;
        if (table_sort_pending()) db_sort_tables(db);
        /* A statement outside a transaction, or COMMIT, is durable before
         * its line is printed. */
        if ((ok || partial) && rows_change) db->dirty = true;
        if (db->implicit_txn) {
            txn_end(db, ok || partial); /* (does nothing after OR ROLLBACK) */
            db->implicit_txn = false;
        }
        if (cold && ok) cold_write_settle(db, cold);
        if (partial && !db->in_txn) {
            db->may_defer = false;
            DbError cerr = {0};
            if (!commits_now(db, out, &cerr)) commit_failed = true;
        }
        if (ok && !db->in_txn && !(put_off = commits_put_off(db, st, cold != NULL)) && !commits_now(db, out, &err)) {
            ok = false;
            commit_failed = true;
            err.off = st->off; /* (errors while running point to the statement's start) */
        }
    }
    if (reads && !db->in_txn) fk_transaction_end(db); /* (defer_foreign_keys was for one) */
    if (db->deferred) text_position(text, stmt_start, line, col, &db->answer_line, &db->answer_col);
    db->may_defer = false;
    if (cold) cold_write_end(db, cold, ok);
    db->noted = NULL;
    if (db->load_failed && !ok) file_damaged(&err, stmt_start);
    db->load_failed = false; /* (a later statement may use other tables) */
    if (commit_failed) store_reset(db); /* the rows in memory are not what the file has */
    else if (!db->in_txn && !put_off) cold_write_cool(db);
    store_end(db);
    if (err.set && err.off == ERR_AT_STATEMENT) err.off = stmt_start;
    if (err.set) {
        db_error_dialect_hint(&err, text, len, stmt_start);
        db_error_default_hint(&err);
        out_discard(out);
        int l, c;
        size_t off = err.off <= len ? err.off : len;
        text_position(text, off, line, col, &l, &c);
        out_error(out, &err, l, c);
    }
    /* (before the answer: a large one, as from read_vectors(), takes longer
     * to free than the statement that follows may take) */
    for (size_t i = 0; i < db->temps.len; i++) table_free(db->temps.items[i]);
    db->temps.len = 0;
    sub_groups_free(db);
    if (db->loaded) {
        db->ctes.len = 0;
        embed_prefetch_clear();
        cold_end(db);
        cache_end();
        arena_reset(&db->stmt_arena);
        db->xpaths = NULL;
        vectors_loaded(db);
    }
    if (put_off) text_position(text, stmt_start, line, col, &line, &col);
    commits_answer(db, out, put_off, line, col);
    const bool words = fts_index_made();
    colidx_statement_end();
    if (colidx_made() || words) db->index_built = true; /* (stored when there is time: db_idle) */
    db->ctes.len = 0;
    embed_prefetch_clear();
    cold_end(db);
    cache_end();
    flags_end(&db->flags);
    arena_reset(&db->stmt_arena);
    db->xpaths = NULL;
    if (db->hub) hub_statement(db, false);
}

void db_execute(Db *db, const char *text, size_t len, int line, int col, Output *out) {
    execute(db, NULL, text, len, line, col, NULL, out);
}

void db_execute_parsed(Db *db, Stmt *st, const char *text, size_t len, int line, int col, Output *out) {
    execute(db, st, text, len, line, col, NULL, out);
}

bool db_execute_read(Db *db, const char *text, size_t len, int line, int col, Output *out) {
    size_t was = out->sink->len;
    db->need_serial = false;
    execute(db, NULL, text, len, line, col, NULL, out);
    if (!db->need_serial) return true;
    db->need_serial = false;
    out_discard(out);
    out->sink->len = was;
    if (out->sink->buf) out->sink->buf[was] = 0;
    return false;
}

void db_execute_params(Db *db, const char *text, size_t len, int line, int col, const Params *params,
                       Output *out) {
    execute(db, NULL, text, len, line, col, params, out);
}

void db_execute_prep(Db *db, Prep *prep, const char *text, size_t len, const Params *params, Output *out) {
    execute(db, prep ? prep_bind(prep, params) : NULL, text, len, 1, 1, params, out);
}

bool db_execute_rows(Db *db, Prep *prep, const char *text, size_t len, const Params *sets, int n, Output *out) {
    Arena a;
    arena_init(&a, 1 << 18);
    Stmt *st = prep_bind_rows(prep, sets, n, &a);
    if (st) execute(db, st, text, len, 1, 1, NULL, out);
    arena_free(&a);
    return st && !out->failed;
}
