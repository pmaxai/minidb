/* B+tree: bulk insert, overflow values, updates, deletes, reopen, free. */
#include "btree.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int failures = 0;
#define CHECK(cond) \
    do { \
        if (!(cond)) { \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
            failures++; \
        } \
    } while (0)

#define N 5000
static uint32_t lens[N + 1];
static int present[N + 1];
static int version[N + 1];

static uint32_t len_for(int64_t id, int ver) { return (uint32_t)((id * 37 + ver * 11) % 300) + (id % 97 == 0 ? 9000 : 0); }

static void fill(uint8_t *buf, int64_t id, int ver, uint32_t len) {
    for (uint32_t i = 0; i < len; i++) buf[i] = (uint8_t)(id * 7 + ver + i);
}

typedef struct { int64_t last; int count; int bad; } ScanState;

static bool visit(void *ud, int64_t rowid, const uint8_t *data, uint32_t len) {
    ScanState *s = ud;
    static uint8_t want[20000];
    if (rowid <= s->last || rowid < 1 || rowid > N || !present[rowid]) s->bad++;
    else {
        fill(want, rowid, version[rowid], len);
        if (len != lens[rowid] || memcmp(want, data, len) != 0) s->bad++;
    }
    s->last = rowid;
    s->count++;
    return true;
}

static int expected_count(void) {
    int c = 0;
    for (int i = 1; i <= N; i++) c += present[i];
    return c;
}

static void verify(Pager *p, PageNo root, bool mark) {
    ScanState s = {0, 0, 0};
    CHECK(bt_scan(p, root, mark, visit, &s));
    CHECK(s.bad == 0);
    CHECK(s.count == expected_count());
}

int main(void) {
    char path[] = "/tmp/minidb-btree-XXXXXX";
    int fd = mkstemp(path);
    CHECK(fd >= 0);
    close(fd);
    char err[256];
    Pager *p = pager_open(path, err, sizeof err);
    CHECK(p != NULL);
    pager_load_done(p);
    BtChange *ch = calloc(N, sizeof(BtChange));
    uint8_t **bufs = calloc(N, sizeof(uint8_t *));

    /* bulk insert of every rowid */
    for (int i = 0; i < N; i++) {
        int64_t id = i + 1;
        lens[id] = len_for(id, 0);
        bufs[i] = malloc(lens[id] + 1);
        fill(bufs[i], id, 0, lens[id]);
        ch[i] = (BtChange){.rowid = id, .data = bufs[i], .len = lens[id]};
        present[id] = 1;
    }
    PageNo root;
    CHECK(bt_apply(p, 0, ch, N, &root));
    CHECK(pager_commit(p, root));
    verify(p, root, false);

    /* delete every 3rd, update every 5th */
    size_t n = 0;
    for (int64_t id = 1; id <= N; id++) {
        if (id % 3 == 0) {
            ch[n++] = (BtChange){.rowid = id, .del = true};
            present[id] = 0;
        } else if (id % 5 == 0) {
            version[id] = 1;
            lens[id] = len_for(id, 1);
            free(bufs[id - 1]);
            bufs[id - 1] = malloc(lens[id] + 1);
            fill(bufs[id - 1], id, 1, lens[id]);
            ch[n++] = (BtChange){.rowid = id, .data = bufs[id - 1], .len = lens[id]};
        }
    }
    CHECK(bt_apply(p, root, ch, n, &root));
    CHECK(pager_commit(p, root));
    verify(p, root, false);
    uint32_t pages = pager_page_count(p);
    pager_close(p);

    /* reopen, load with marks; freed pages get reused */
    p = pager_open(path, err, sizeof err);
    CHECK(p && pager_root(p) == root);
    verify(p, root, true);
    pager_load_done(p);
    ch[0] = (BtChange){.rowid = 1, .del = true};
    present[1] = 0;
    CHECK(bt_apply(p, root, ch, 1, &root));
    CHECK(pager_commit(p, root));
    CHECK(pager_page_count(p) == pages); /* no growth: free pages reused */
    verify(p, root, false);

    /* delete everything */
    n = 0;
    for (int64_t id = 1; id <= N; id++) {
        if (present[id]) ch[n++] = (BtChange){.rowid = id, .del = true};
        present[id] = 0;
    }
    CHECK(bt_apply(p, root, ch, n, &root));
    CHECK(root == 0);
    CHECK(pager_commit(p, root));
    pager_close(p);
    for (int i = 0; i < N; i++) free(bufs[i]);
    free(bufs);
    free(ch);
    unlink(path);
    return failures ? 1 : 0;
}
