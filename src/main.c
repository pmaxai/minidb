/* Command line: ./minidb [--json] [--branch NAME] [PATH]
 *               ./minidb --describe PATH
 *               ./minidb --requests [--branch NAME] [PATH]  (JSON requests, requests.h)
 * Reads SQL from standard input and runs each statement as soon as it is
 * complete. Exit code 0 whenever the input was processed. */
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "exec.h"
#include "output.h"
#include "reader.h"
#include "requests.h"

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
                    "       minidb --requests [--branch NAME] [PATH]\n");
    return 2;
}

int main(int argc, char **argv) {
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
    if ((branch || describe) && path && !db_load(db, errbuf, sizeof errbuf)) {
        fprintf(stderr, "minidb: cannot open %s: %s\n", path, errbuf);
        db_close(db);
        return 1;
    }
    if (branch && !db_use_branch(db, branch, errbuf, sizeof errbuf)) {
        fprintf(stderr, "minidb: --branch %s: %s\n", branch, errbuf);
        db_close(db);
        return 1;
    }
    if (describe) {
        db_describe(db, stdout);
        db_close(db);
        return 0;
    }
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
    const char *text;
    size_t len;
    int line, col;
    while (reader_next(&rd, &text, &len, &line, &col)) {
        db_execute(db, text, len, line, col, &out);
    }
    reader_free(&rd);
    out_free(&out);
#if FREE_AT_EXIT
    db_close(db);
#else
    /* Every statement is committed (or, in an unfinished transaction,
     * dropped) and every line flushed already: freeing each row of a big
     * database only delays the exit. The checking build frees everything
     * so that its leak report stays meaningful. */
    (void)db;
    fflush(stdout);
#endif
    return 0;
}
