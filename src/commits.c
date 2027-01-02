/* Commits of waiting statements together: see commits.h. */
#include "commits.h"

#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "fkey.h"
#include "store.h"
#include "temp.h"

enum {
    GROUP_US = 2000,        /* a group is written after this long … */
    QUICK_US = 1000,        /* … or once a statement took this long */
    LINES_MAX = 1 << 20,    /* … or with this many bytes of answers */
    TEXT_MAX = 1 << 14,     /* longer statements are worth a commit of their own */
    /* Method wide: a group of few statements may last longer (1,000 vectors
     * or 100 texts with their embed() each: a sync costs milliseconds,
     * which ten such statements one after the other pay ten times). Many
     * quick ones are grouped as ever: their answers are many, and the
     * client reads them while the next statements run. */
    WIDE_HELD = 32,         /* with fewer answers held back a group goes on after GROUP_US … */
    WIDE_GROUP_US = 100000, /* … for this long at most, … */
    WIDE_QUICK_US = 20000,  /* … made of statements that take no longer than this … */
    WIDE_TEXT_MAX = 1 << 20 /* … and are not longer than this */
};

static bool wide(void) {
    static _Thread_local int w = -1;
    if (w < 0) w = strcmp(default_method("commits"), "wide") == 0;
    return w;
}

static int64_t now_us(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000000 + t.tv_nsec / 1000;
}

/* Does the text begin with INSERT, REPLACE, UPDATE or DELETE? */
static bool looks_like_dml(const char *s, size_t n) {
    static const char *const words[] = {"insert", "update", "delete", "replace"};
    size_t i = 0;
    while (i < n && (s[i] == ' ' || s[i] == '\n' || s[i] == '\r' || s[i] == '\t')) i++;
    for (size_t w = 0; w < sizeof words / sizeof *words; w++) {
        const size_t k = strlen(words[w]);
        if (n - i > k && ascii_casecmp_n(s + i, k, words[w], k) == 0 && (s[i + k] == ' ' || s[i + k] == '\n')) return true;
    }
    return false;
}

bool db_groups_commits(const Db *db) {
    return db->pager && !db_shares(db) && strcmp(default_method("commits"), "single") != 0;
}

void db_next_is(Db *db, const char *text, size_t len) {
    CommitGroup *g = &db->group;
    g->more = text && len <= (wide() ? WIDE_TEXT_MAX : TEXT_MAX) && looks_like_dml(text, len);
    if (g->more || g->open) g->start = now_us();
}

/* The changed table, if st is a statement that may wait in a group. */
static const Table *group_table(Db *db, const Stmt *st) {
    if (st->explain || st->nctes) return NULL;
    const char *name = st->kind == ST_INSERT   ? st->insert->table
                       : st->kind == ST_UPDATE ? st->update->table
                       : st->kind == ST_DELETE ? st->del->table
                                               : NULL;
    const Table *t = name ? catalog_find(&db->catalog, name) : NULL;
    return t && !has_triggers(db, t) && !fk_matters(db, t) && store_table_ready(t) ? t : NULL;
}

/* May the group stay open after the running statement? */
static bool goes_on(const Db *db) {
    const CommitGroup *g = &db->group;
    if (!g->more || g->lines.len > LINES_MAX) return false;
    const int64_t now = now_us();
    if (wide()) {
        if (now - g->start > WIDE_QUICK_US) return false;
        if (g->open && now - g->since > GROUP_US && (g->held.len >= WIDE_HELD || now - g->since > WIDE_GROUP_US)) return false;
    } else if (now - g->start > QUICK_US || (g->open && now - g->since > GROUP_US)) {
        return false;
    }
    return !pager_lock_wanted(db->pager);
}

/* The group is written, or lost: then the answers held back of changes
 * turn into errors, those of statements that had failed anyway stay. */
static void settle(Db *db, const Output *out, bool ok) {
    CommitGroup *g = &db->group;
    g->open = false;
    if (!ok) {
        StrBuf all = {0};
        for (size_t i = 0; i < g->held.len; i++) {
            const HeldAnswer *h = &g->held.items[i];
            const size_t end = i + 1 < g->held.len ? g->held.items[i + 1].from : g->lines.len;
            if (!h->changed) {
                sb_append(&all, g->lines.buf + h->from, end - h->from);
                continue;
            }
            DbError e = {0};
            db_error(&e, "internal_error", 0, "cannot write the database file");
            db_error_default_hint(&e);
            Output o;
            out_init_buf(&o, &all);
            o.json = out->json;
            out_error(&o, &e, h->line, h->col);
            out_flush(&o);
            out_free(&o);
        }
        sb_free(&g->lines);
        g->lines = all;
    }
    g->held.len = 0;
}

/* Prints the lines of a settled group. The file's lock is given back
 * before: whoever reads them may wait for another process first. */
static void print_held(Db *db, Output *out) {
    CommitGroup *g = &db->group;
    if (g->open || !g->lines.len) return;
    out_lines(out, g->lines.buf, g->lines.len);
    sb_clear(&g->lines);
}

bool commits_now(Db *db, const Output *out, DbError *err) {
    const bool ok = store_commit(db, err);
    if (db->group.open) settle(db, out, ok);
    return ok;
}

/* Writes the group between two statements. */
static void finish(Db *db, Output *out) {
    DbError err = {0};
    if (!commits_now(db, out, &err)) store_reset(db);
    store_end(db);
    print_held(db, out);
}

void commits_enter(Db *db, const Stmt *st, Output *out) {
    if (db->group.open && !(st && group_table(db, st))) finish(db, out);
}

bool commits_put_off(Db *db, const Stmt *st, bool slow) {
    CommitGroup *g = &db->group;
    const Table *t = slow || !g->more ? NULL : group_table(db, st);
    if (!t || (t->temp && !g->open) || !goes_on(db)) return false; /* (a TEMP table's rows need no commit, and took no lock) */
    if (!g->open) g->since = g->start;
    return g->open = true;
}

void commits_answer(Db *db, Output *out, bool changed, int line, int col) {
    CommitGroup *g = &db->group;
    if (g->open && !changed && !goes_on(db)) finish(db, out); /* (it failed, and nothing comes to write the group) */
    print_held(db, out);
    if (g->open) {
        vec_push(&g->held, ((HeldAnswer){g->lines.len, line, col, changed}));
        out->sink = &g->lines;
        out_flush(out);
        out->sink = NULL;
    } else {
        out_flush(out);
    }
    g->more = false;
}

void commits_free(Db *db) {
    sb_free(&db->group.lines);
    vec_free(&db->group.held);
}
