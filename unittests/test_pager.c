/* Pager: commit, reopen, several openers, readers' pins, page reuse, torn
 * meta pages, unfinished one-sync commits, rollback, free chunks. */
#include "pager.h"

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static int failures = 0;
#define CHECK(cond) \
    do { \
        if (!(cond)) { \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
            failures++; \
        } \
    } while (0)

static char path[] = "/tmp/minidb-pager-XXXXXX";
static char err[256];

/* A page of the running commit filled with v. */
static bool put(Pager *p, PageNo n, int v) {
    uint8_t buf[PAGE_SIZE];
    pg_init(buf, PG_CHAIN, 0, 0, pager_next_gen(p));
    memset(buf + PAGE_HDR, v, PAGE_SIZE - PAGE_HDR);
    return pager_write(p, n, buf);
}

static int val(Pager *p, PageNo n) {
    const uint8_t *b = pager_page(p, n);
    return b ? b[PAGE_SIZE - 1] : -1;
}

typedef struct Count {
    size_t free, used;
} Count;

static void count(void *ud, PageNo n, bool used) {
    (void)n;
    Count *c = ud;
    if (used) c->used++;
    else c->free++;
}

static size_t free_pages(Pager *p, const PagerView *v) {
    Count c = {0};
    CHECK(pager_each_page(p, v, count, &c));
    return c.free;
}

static bool root_is(const PagerView *v, const char *s) {
    return v->root_len == strlen(s) && memcmp(v->root, s, v->root_len) == 0;
}

/* Runs fn in another process (locks are per process). */
static int in_child(int (*fn)(void)) {
    pid_t pid = fork();
    if (pid == 0) _exit(fn());
    int st = 0;
    waitpid(pid, &st, 0);
    return WIFEXITED(st) ? WEXITSTATUS(st) : 99;
}

/* A commit by another process that writes one page and frees old. */
static PageNo child_free;
static int child_commit(void) {
    Pager *p = pager_open(path, err, sizeof err);
    PagerView v = {0};
    if (!p || !pager_lock(p, 0)) return 10;
    if (!pager_read_newest(p, &v) || !pager_begin(p, &v)) return 11;
    PageNo n = pager_alloc(p);
    if (!put(p, n, 0x77)) return 12;
    if (child_free) pager_free(p, child_free, 1);
    if (!pager_commit(p, &v, "child", 5)) return 13;
    pager_view_free(&v);
    pager_close(p);
    return (int)n;
}

static int child_lock(void) {
    Pager *p = pager_open(path, err, sizeof err);
    int busy = p && !pager_lock(p, 30);
    pager_close(p);
    return busy;
}

/* Holds the lock aside for 50 ms after a byte in the pipe. */
static int aside_pipe[2];
static int child_aside(void) {
    Pager *p = pager_open(path, err, sizeof err);
    bool ok = p && pager_lock_aside(p);
    if (write(aside_pipe[1], ok ? "y" : "n", 1) != 1) return 9;
    usleep(50000);
    if (ok) pager_unlock(p);
    pager_close(p);
    return ok ? 1 : 2;
}

int main(void) {
    int fd = mkstemp(path);
    CHECK(fd >= 0);
    close(fd);
    Pager *p = pager_open(path, err, sizeof err);
    PagerView v = {0};
    CHECK(p && pager_pin_newest(p, &v) && v.gen == 1 && v.page_count == 2 && v.root_len == 0);
    CHECK(pager_lock(p, 0) && pager_begin(p, &v));
    PageNo a = pager_alloc(p), b = pager_alloc(p);
    CHECK(a == 2 && b == 3 && put(p, a, 0xAA) && put(p, b, 0xBB));
    CHECK(pager_new_page(p, a) && pager_new_page(p, a)[PAGE_SIZE - 1] == 0xAA);
    CHECK(pager_commit(p, &v, "one", 3));
    CHECK(v.gen == 2 && root_is(&v, "one"));
    pager_unpin(p, 1);
    pager_unlock(p);

    /* another process sees it, commits; we see that */
    CHECK(!pager_newer(p, v.gen));
    child_free = a;
    CHECK(pager_pin_newest(p, &v)); /* we read generation 2, which has page a */
    CHECK(in_child(child_commit) == 4);
    CHECK(pager_newer(p, v.gen) && v.gen == 2 && val(p, a) == 0xAA);
    child_free = 0;
    int n5 = in_child(child_commit);
    CHECK(n5 == 5 && val(p, a) == 0xAA); /* a is free, but we still read it */
    pager_unpin(p, 2);
    CHECK(in_child(child_commit) == (int)a && val(p, a) == 0x77);
    CHECK(pager_pin_newest(p, &v) && v.gen == 5 && root_is(&v, "child"));
    pager_unpin(p, 5);

    /* a lock held aside is waited for, whatever the timeout */
    CHECK(pipe(aside_pipe) == 0);
    pid_t side = fork();
    if (side == 0) _exit(child_aside());
    char got = 0;
    int st = 0;
    CHECK(read(aside_pipe[0], &got, 1) == 1 && got == 'y');
    CHECK(!pager_lock_aside(p) && pager_lock(p, 0));
    waitpid(side, &st, 0);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 1);
    CHECK(in_child(child_aside) == 2);
    pager_unlock(p);

    /* one writer at a time */
    CHECK(pager_lock(p, 0));
    CHECK(in_child(child_lock) == 1);

    /* freed pages come back one commit later, not in the same one; those
     * the commit itself wrote at once */
    CHECK(pager_begin(p, &v));
    pager_free(p, b, 2);
    PageNo c = pager_alloc(p);
    CHECK(c == 6 && put(p, c, 1));
    pager_free(p, c, pager_next_gen(p));
    CHECK(pager_alloc(p) == c && put(p, c, 2));
    CHECK(pager_commit(p, &v, "x", 1));
    CHECK(val(p, b) == 0xBB && val(p, c) == 2 && free_pages(p, &v) == 1);
    CHECK(pager_begin(p, &v) && pager_alloc(p) == b);
    pager_rollback(p);
    CHECK(pager_begin(p, &v) && pager_alloc(p) == b);
    pager_rollback(p);

    /* a long root record, and many free pages (chunks): all accounted for */
    char *big = malloc(9000);
    memset(big, 'r', 9000);
    PageNo many[3000];
    CHECK(pager_begin(p, &v));
    for (int i = 0; i < 3000; i++) {
        many[i] = pager_alloc(p);
        CHECK(put(p, many[i], i & 0xFF));
    }
    uint64_t born = pager_next_gen(p);
    CHECK(pager_commit(p, &v, big, 9000) && v.root_len == 9000 && v.root[8999] == 'r');
    uint32_t pages = v.page_count;
    CHECK(pager_begin(p, &v));
    for (int i = 0; i < 3000; i++) pager_free(p, many[i], born);
    CHECK(pager_commit(p, &v, "y", 1));
    for (int round = 0; round < 40; round++) { /* taken up again, no growth */
        CHECK(pager_begin(p, &v));
        for (int i = 0; i < 70; i++) CHECK(put(p, pager_alloc(p), round));
        CHECK(pager_commit(p, &v, "y", 1));
    }
    CHECK(v.page_count <= pages + 16);
    Count k = {0};
    CHECK(pager_each_page(p, &v, count, &k));
    /* free or used by the free list, but for: child pages, c, 40 × 70 */
    CHECK(k.free + k.used + 2 + 3 + 1 + 40 * 70 == v.page_count);
    free(big);

    /* reopen */
    uint64_t gen = v.gen;
    pager_close(p);
    pager_view_free(&v);
    p = pager_open(path, err, sizeof err);
    CHECK(p && pager_pin_newest(p, &v) && v.gen == gen && root_is(&v, "y"));
    pager_close(p);

    /* a torn newest meta page: the older image is used */
    fd = open(path, O_RDWR);
    uint8_t junk = 0x5A;
    CHECK(fd >= 0 && pwrite(fd, &junk, 1, (off_t)(gen & 1) * PAGE_SIZE + 2000) == 1);
    close(fd);
    pager_view_free(&v);
    p = pager_open(path, err, sizeof err);
    CHECK(p && pager_pin_newest(p, &v) && v.gen == gen - 1);
    pager_close(p);

    /* one-sync commits: the meta lists the pages the commit wrote. A
     * listed page that is not on disk as written (power lost before the
     * sync finished) makes that meta an unfinished commit: the older
     * image is used, and the broken meta is forgotten. */
    unlink(path);
    pager_view_free(&v);
    p = pager_open(path, err, sizeof err);
    CHECK(p && pager_lock(p, 0) && pager_read_newest(p, &v) && pager_begin(p, &v));
    PageNo x = pager_alloc(p);
    CHECK(put(p, x, 0x11) && pager_commit(p, &v, "x", 1) && pager_begin(p, &v));
    PageNo y = pager_alloc(p);
    CHECK(put(p, y, 0x22) && put(p, y, 0x23)); /* the last write counts */
    CHECK(pager_commit(p, &v, "y", 1));
    gen = v.gen;
    pager_close(p);
    pager_view_free(&v);
    p = pager_open(path, err, sizeof err);
    CHECK(p && pager_pin_newest(p, &v) && v.gen == gen && root_is(&v, "y") && val(p, y) == 0x23);
    pager_close(p);
    fd = open(path, O_RDWR);
    CHECK(pwrite(fd, &junk, 1, (off_t)y * PAGE_SIZE + 4000) == 1);
    close(fd);
    for (int i = 0; i < 2; i++) { /* stays on the older image */
        pager_view_free(&v);
        p = pager_open(path, err, sizeof err);
        CHECK(p && pager_pin_newest(p, &v) && v.gen == gen - 1 && root_is(&v, "x"));
        if (i == 0) pager_close(p);
    }
    /* a page written and freed again in one commit is not listed: the
     * next commit may reuse it, and dies before its meta is written */
    CHECK(pager_lock(p, 0) && pager_begin(p, &v));
    PageNo keep = pager_alloc(p), gone = pager_alloc(p);
    CHECK(put(p, keep, 0x31) && put(p, gone, 0x32));
    pager_free(p, gone, pager_next_gen(p));
    CHECK(pager_commit(p, &v, "keep", 4) && pager_begin(p, &v));
    gen = v.gen;
    CHECK(pager_alloc(p) == gone);
    for (int i = 0; i < 1100; i++) CHECK(put(p, i ? pager_alloc(p) : gone, 0x33)); /* (the buffer fills: written out) */
    pager_close(p); /* killed before its commit */
    pager_view_free(&v);
    p = pager_open(path, err, sizeof err);
    CHECK(p && pager_pin_newest(p, &v) && v.gen == gen && root_is(&v, "keep") && val(p, keep) == 0x31);
    CHECK(pager_page(p, v.page_count) == NULL && pager_page(p, 0) == NULL);
    pager_close(p);
    pager_view_free(&v);

    /* not a database */
    fd = open(path, O_RDWR | O_TRUNC);
    CHECK(write(fd, "hello", 5) == 5);
    close(fd);
    CHECK(pager_open(path, err, sizeof err) == NULL);
    unlink(path);
    return failures ? 1 : 0;
}
