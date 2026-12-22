/* Command line: ./minidb [--json] [--branch NAME] [PATH]
 *               ./minidb --describe PATH
 *               ./minidb --requests [--branch NAME] [PATH]  (JSON requests, requests.h)
 *               ./minidb serve PATH [--socket FILE] [--listen HOST:PORT] [--max-connections N]  (server.h)
 * Reads SQL from standard input and runs each statement as soon as it is
 * complete. Exit code 0 whenever the input was processed. */
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "exec.h"
#include "output.h"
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

static bool over(void *ud) { return reader_over(ud); }

/* Before waiting for input. */
static void idle(void *ud) {
    Session *s = ud;
    out_sync(s->out);
    db_idle(s->db, STDIN_FILENO);
    if (s->pl) pipeline_idle(s->pl, s->rd);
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
    db_set_over(db, over, &rd);
    const char *text;
    size_t len;
    int line, col;
    /* (area statements: waiting SELECTs on all cores, pipeline.h; area
     * commits: the statement that waits next is told to the session) */
    Pipeline *pl = json ? pipeline_new(db, &out) : NULL;
    session.pl = pl;
    const bool groups = db_groups_commits(db);
    bool have = reader_next(&rd, &text, &len, &line, &col);
    while (have) {
        PipelineLook look = pl ? pipeline_look(pl, text, len) : PL_PLAIN;
        if (look == PL_RUN && reader_more(&rd) && pipeline_ready(pl)) {
            have = pipeline_run(pl, &rd, &text, &len, &line, &col);
            continue;
        }
        const char *next = NULL;
        size_t next_len = 0;
        if (!reader_peek(&rd, &next, &next_len)) next = NULL;
        if (groups) db_next_is(db, next, next_len);
        out_next(&out, next != NULL);
        if (look == PL_PLAIN) {
            db_execute(db, text, len, line, col, &out);
        } else {
            int64_t t0 = pipeline_now();
            db_execute(db, text, len, line, col, &out);
            pipeline_note(pl, pipeline_now() - t0);
        }
        have = reader_next(&rd, &text, &len, &line, &col);
    }
    out_sync(&out);
    db_done(db);
    pipeline_trace(pl);
    reader_free(&rd);
    out_free(&out);
#if FREE_AT_EXIT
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
