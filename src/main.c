/* Command line: ./minidb [--json] [--branch NAME] [PATH]
 *               ./minidb --describe PATH
 *               ./minidb --requests [--branch NAME] [PATH]  (JSON requests, requests.h)
 *               ./minidb serve PATH [--socket FILE] [--listen HOST:PORT] [--max-connections N]  (server.h)
 * Reads SQL from standard input and runs each statement as soon as it is
 * complete. Exit code 0 whenever the input was processed. */
#include <poll.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "exec.h"
#include "output.h"
#include "ahead.h"
#include "pipeline.h"
#include "reader.h"
#include "requests.h"
#include "server.h"

/* The checking build (sanitizers) frees everything before exiting. */
#if defined(__SANITIZE_ADDRESS__)
#define FREE_AT_EXIT 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define FREE_AT_EXIT 1
#endif
#endif
#ifndef FREE_AT_EXIT
#define FREE_AT_EXIT 0
#endif

static int usage(void) {
    fprintf(stderr, "usage: minidb [--json] [--branch NAME] [PATH]\n       minidb --describe PATH\n"
                    "       minidb --requests [--branch NAME] [PATH]\n"
                    "       minidb serve PATH [--socket FILE] [--listen HOST:PORT] [--max-connections N]\n");
    return 2;
}

static int serve(int argc, char **argv) {
    ServerOptions o = {.max_connections = 64};
    for (int i = 2; i < argc; i++) {
        bool more = i + 1 < argc;
        if (strcmp(argv[i], "--socket") == 0 && more) {
            o.socket = argv[++i];
        } else if (strcmp(argv[i], "--listen") == 0 && more) {
            o.listen = argv[++i];
        } else if (strcmp(argv[i], "--max-connections") == 0 && more) {
            char *end;
            long n = strtol(argv[++i], &end, 10);
            if (*end || n < 1 || n > 100000) return usage();
            o.max_connections = (int)n;
        } else if (argv[i][0] == '-' && argv[i][1] == '-') {
            return usage();
        } else if (!o.path) {
            o.path = argv[i];
        } else {
            return usage();
        }
    }
    return o.path ? server_run(&o) : usage();
}

typedef struct Session {
    Db *db;
    Output *out;
    Pipeline *pl;
    const StmtReader *rd;
} Session;

static InputLeft left(void *ud) { return reader_left(ud); }

/* Before waiting for input. */
static void idle(void *ud) {
    Session *s = ud;
    out_sync(s->out);
    db_idle(s->db, STDIN_FILENO);
    if (s->pl) pipeline_idle(s->pl, s->rd);
#ifdef __linux__
    /* (experiment, proposals/input_wait-light.md: for MINIDB_INPUT_WAIT_MS
     * milliseconds, default 2000, the wait for input is in steps of
     * MINIDB_INPUT_WAIT_US microseconds instead of one read) */
    static long step_us = -1, for_ms;
    if (step_us < 0) {
        step_us = getenv("MINIDB_INPUT_WAIT_US") ? atol(getenv("MINIDB_INPUT_WAIT_US")) : 0;
        for_ms = getenv("MINIDB_INPUT_WAIT_MS") ? atol(getenv("MINIDB_INPUT_WAIT_MS")) : 2000;
    }
    if (step_us > 0) {
        struct timespec t0, t;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        for (;;) {
            struct pollfd f = {.fd = STDIN_FILENO, .events = POLLIN};
            const struct timespec to = {.tv_sec = 0, .tv_nsec = step_us * 1000};
            if (ppoll(&f, 1, &to, NULL) != 0) break;
            clock_gettime(CLOCK_MONOTONIC, &t);
            if ((t.tv_sec - t0.tv_sec) * 1000L + (t.tv_nsec - t0.tv_nsec) / 1000000 > for_ms) break;
        }
    }
#endif
}

int main(int argc, char **argv) {
    if (argc > 1 && strcmp(argv[1], "serve") == 0) return serve(argc, argv);
    bool json = false;
    const char *path = NULL;
    const char *branch = NULL;
    bool describe = false;
    bool requests = false;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--json") == 0) {
            json = true;
        } else if (strcmp(argv[i], "--requests") == 0) {
            requests = true;
        } else if (strcmp(argv[i], "--describe") == 0) {
            describe = true;
        } else if (strcmp(argv[i], "--branch") == 0) {
            if (++i >= argc) return usage();
            branch = argv[i];
        } else if (argv[i][0] == '-' && argv[i][1] == '-') {
            return usage();
        } else if (!path) {
            path = argv[i];
        } else {
            return usage();
        }
    }
    if ((describe && !path) || (describe && requests)) return usage();

    char errbuf[256] = "";
    Db *db = db_open(path, errbuf, sizeof errbuf);
    if (!db) {
        fprintf(stderr, "minidb: cannot open %s: %s\n", path ? path : ":memory:", errbuf);
        /* (--branch or --describe need the file: wrong arguments) */
        if (describe || branch || !path) return 1;
        /* the input is still read: each statement answers internal_error */
        db = db_open_failed(errbuf);
        if (!db) return 1;
    }
    if (branch && !db_use_branch(db, branch, errbuf, sizeof errbuf)) {
        fprintf(stderr, "minidb: --branch %s: %s\n", branch, errbuf);
        db_close(db);
        return 1;
    }
    if (describe) {
        bool ok = db_describe(db, stdout);
        if (!ok) fprintf(stderr, "minidb: cannot open %s: database file is corrupt\n", path);
        db_close(db);
        return ok ? 0 : 1;
    }
    static char lines[1 << 16]; /* (answers that wait for others: output.h) */
    setvbuf(stdout, lines, _IOFBF, sizeof lines);
    Output out;
    out_init(&out, stdout, json || requests);
    if (requests) {
        requests_run(db, STDIN_FILENO, &out);
        out_free(&out);
#if FREE_AT_EXIT
        db_close(db);
#else
        fflush(stdout);
#endif
        return 0;
    }
    StmtReader rd;
    reader_init(&rd, STDIN_FILENO);
    Session session = {db, &out, NULL, &rd};
    rd.idle = idle;
    rd.idle_ud = &session;
    out.lazy = true;
    db_set_left(db, left, &rd);
    const char *text;
    size_t len;
    int line, col;
    /* (area statements: waiting SELECTs on all cores, pipeline.h; area
     * commits: the statement that waits next is told to the session) */
    Pipeline *pl = json ? pipeline_new(db, &out) : NULL;
    rd.widen_full = pl && pipeline_batches(pl);
    session.pl = pl;
    const bool groups = db_groups_commits(db);
    /* (method ahead: the statement that waits next is parsed meanwhile,
     * ahead.h. Its text must stay where it is while it is parsed: what
     * was asked for is taken or settled before the reader's buffer may
     * move, which it does not for a statement it has whole) */
    Ahead *ah = ahead_new();
    bool have = reader_next(&rd, &text, &len, &line, &col);
    while (have) {
        struct Stmt *st = ah ? ahead_take(ah, text, len) : NULL;
        const PipelineLook look = pl ? pipeline_look(pl, text, len) : PL_PLAIN;
        if (look == PL_RUN && reader_more(&rd) && pipeline_ready(pl)) {
            if (st) ahead_done(ah);
            if (ah) ahead_settle(ah);
            have = pipeline_run(pl, &rd, &text, &len, &line, &col);
            continue;
        }
        if (ah && ahead_wants(ah, text, len)) reader_widen(&rd);
        const char *next = NULL, *next2;
        size_t next_len = 0, next2_len;
        if (!reader_peek(&rd, &next, &next_len)) next = NULL;
        if (ah && next) {
            ahead_ask(ah, next, next_len, 1);
            if (reader_peek2(&rd, &next2, &next2_len)) ahead_ask(ah, next2, next2_len, 2);
        }
        if (groups) db_next_is(db, next, next_len);
        out_next(&out, next != NULL);
        const int64_t t0 = look == PL_PLAIN ? 0 : pipeline_now();
        if (st) db_execute_parsed(db, st, text, len, line, col, &out);
        else db_execute(db, text, len, line, col, &out);
        if (st) ahead_done(ah);
        if (t0) pipeline_note(pl, pipeline_now() - t0);
        have = reader_next(&rd, &text, &len, &line, &col);
    }
    out_sync(&out);
    db_done(db);
    pipeline_trace(pl);
    if (ah) ahead_settle(ah);
    ahead_trace(ah);
    reader_free(&rd);
    out_free(&out);
#if FREE_AT_EXIT
    ahead_free(ah);
    pipeline_free(pl);
    db_close(db);
#else
    /* Every statement is committed (or, in an unfinished transaction,
     * dropped) and every line flushed already: freeing each row of a big
     * database only delays the exit. The checking build frees everything
     * so that its leak report stays meaningful. */
    (void)db;
    (void)pl;
    fflush(stdout);
#endif
    return 0;
}
