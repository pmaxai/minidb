/* Pager: commit, reopen, torn meta page fallback, rollback, page reuse. */
#include "pager.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>

static int failures = 0;
#define CHECK(cond) \
    do { \
        if (!(cond)) { \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
            failures++; \
        } \
    } while (0)

static void fill(uint8_t *buf, int v) { memset(buf, v, PAGE_SIZE); }

int main(void) {
    char path[] = "/tmp/minidb-pager-XXXXXX";
    int fd = mkstemp(path);
    CHECK(fd >= 0);
    close(fd);
    char err[256];
    uint8_t buf[PAGE_SIZE], got[PAGE_SIZE];

    Pager *p = pager_open(path, err, sizeof err);
    CHECK(p && pager_root(p) == 0 && pager_page_count(p) == 2);
    pager_load_done(p);
    PageNo a = pager_alloc(p), b = pager_alloc(p);
    CHECK(a == 2 && b == 3);
    fill(buf, 0xAA);
    CHECK(pager_write(p, a, buf));
    fill(buf, 0xBB);
    CHECK(pager_write(p, b, buf));
    CHECK(pager_commit(p, b));
    uint64_t gen = pager_generation(p);
    pager_close(p);

    /* reopen: root and pages survive */
    p = pager_open(path, err, sizeof err);
    CHECK(p && pager_root(p) == b && pager_page_count(p) == 4 && pager_generation(p) == gen);
    CHECK(pager_read(p, a, got) && got[0] == 0xAA && got[PAGE_SIZE - 1] == 0xAA);
    pager_mark_used(p, b); /* a is not reachable: free */
    pager_load_done(p);
    PageNo c = pager_alloc(p);
    CHECK(c == a);
    fill(buf, 0xCC);
    CHECK(pager_write(p, c, buf));
    pager_free(p, b);
    CHECK(pager_commit(p, c));
    /* b is free only after that commit */
    PageNo d = pager_alloc(p);
    CHECK(d == b);
    pager_rollback(p);
    PageNo e = pager_alloc(p);
    CHECK(e == b);
    pager_rollback(p);
    pager_close(p);

    /* a torn newest meta page: the older image is used */
    fd = open(path, O_RDWR);
    CHECK(fd >= 0);
    p = pager_open(path, err, sizeof err);
    uint64_t newest = pager_generation(p);
    int slot = (int)(newest % 2 == 0 ? 1 : 0); /* gen 1 -> slot 0, then alternating */
    pager_close(p);
    uint8_t junk = 0x5A;
    CHECK(pwrite(fd, &junk, 1, (off_t)slot * PAGE_SIZE + 100) == 1);
    close(fd);
    p = pager_open(path, err, sizeof err);
    CHECK(p && pager_generation(p) == newest - 1 && pager_root(p) == b);
    pager_close(p);

    /* not a database */
    fd = open(path, O_RDWR | O_TRUNC);
    CHECK(write(fd, "hello", 5) == 5);
    close(fd);
    CHECK(pager_open(path, err, sizeof err) == NULL);
    unlink(path);
    return failures ? 1 : 0;
}
