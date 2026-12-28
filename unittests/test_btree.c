/* B+tree: bulk insert, chains, updates, deletes, reopen, random batches
 * against a model, what changed since a generation, freeing. */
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

#define N 6000
static uint32_t lens[N + 1];
static int version[N + 1]; /* 0 = not in the tree */

static uint32_t len_for(int64_t id, int ver) { return (uint32_t)((id * 37 + ver * 11) % 300) + (id % 97 == 0 ? 9000 : 0); }

static void fill(uint8_t *buf, int64_t id, int ver, uint32_t len) {
    for (uint32_t i = 0; i < len; i++) buf[i] = (uint8_t)(id * 7 + ver + i);
}

typedef struct {
    int64_t last;
    int count, bad;
    uint64_t kept;
} ScanState;

static bool visit(void *ud, int64_t rowid, const uint8_t *data, uint32_t len) {
    ScanState *s = ud;
    static uint8_t want[20000];
    if (rowid <= s->last || rowid < 1 || rowid > N || !version[rowid]) s->bad++;
    else {
        fill(want, rowid, version[rowid], len);
        if (len != lens[rowid] || memcmp(want, data, len) != 0) s->bad++;
    }
    s->last = rowid;
    s->count++;
    return true;
}

static int in_model(int64_t lo, int64_t hi) {
    int c = 0;
    for (int64_t i = lo; i <= hi; i++) c += version[i] != 0;
    return c;
}

static bool keep(void *ud, uint64_t rows, int64_t max) {
    ScanState *s = ud;
    if (max <= s->last || max > N || !version[max]) s->bad++;
    s->kept += rows;
    s->last = max;
    return true;
}

static bool any_page(void *ud, PageNo n) {
    (void)n;
    ++*(size_t *)ud;
    return true;
}

static void verify(Pager *p, const PagerView *v, const BtTree *t, uint64_t since) {
    ScanState s = {0};
    CHECK(bt_scan(p, t->root, visit, &s));
    CHECK(s.bad == 0 && s.count == in_model(1, N) && t->rows == (uint64_t)s.count);
    s = (ScanState){0};
    BtDelta cb = {.row = visit, .keep = keep, .ud = &s};
    CHECK(bt_delta(p, t, since, &cb));
    CHECK(s.bad == 0 && s.kept + (uint64_t)s.count == t->rows);
    size_t pages = 0;
    const char *bad = bt_check(p, t, v->gen, any_page, &pages);
    if (bad) fprintf(stderr, "bt_check: %s\n", bad);
    CHECK(!bad);
}

/* Many rowids at once: some there and some not, close to each other or far. */
static void verify_each(Pager *p, const BtTree *t) {
    static int64_t ids[N + 40];
    for (int round = 0; round < 6; round++) {
        const int64_t lo = rand() % (N + 20) - 5;
        size_t n = 0;
        int there = 0;
        for (int64_t id = lo; id <= N + 20; id += 1 + rand() % (round % 2 ? 3 : 400)) {
            ids[n++] = id;
            there += id >= 1 && id <= N && version[id] != 0;
        }
        ScanState s = {0};
        CHECK(bt_get_each(p, t->root, ids, n, visit, &s) && s.bad == 0 && s.count == there);
    }
}

static uint8_t *bufs[N];
static BtChange ch[N];

static void upsert(size_t i, int64_t id) {
    version[id]++;
    lens[id] = len_for(id, version[id]);
    free(bufs[i]);
    bufs[i] = malloc(lens[id] + 1);
    fill(bufs[i], id, version[id], lens[id]);
    ch[i] = (BtChange){.rowid = id, .data = bufs[i], .len = lens[id]};
}

static void commit(Pager *p, PagerView *v, BtTree *t, size_t n) {
    CHECK(pager_begin(p, v));
    CHECK(bt_apply(p, t, ch, n, NULL, t));
    CHECK(pager_commit(p, v, "r", 1));
    CHECK(!n || t->gen == v->gen); /* (also a tree that lost all pages but an old one: other processes go by it) */
}

int main(void) {
    char path[] = "/tmp/minidb-btree-XXXXXX";
    int fd = mkstemp(path);
    CHECK(fd >= 0);
    close(fd);
    char err[256];
    Pager *p = pager_open(path, err, sizeof err);
    PagerView v = {0};
    CHECK(p && pager_lock(p, 0) && pager_read_newest(p, &v));
    BtTree t = {0};

    /* bulk insert of the first 5000 rowids */
    for (int i = 0; i < 5000; i++) upsert((size_t)i, i + 1);
    commit(p, &v, &t, 5000);
    verify(p, &v, &t, 0);

    /* delete every 3rd, update every 5th */
    size_t n = 0;
    for (int64_t id = 1; id <= 5000; id++) {
        if (id % 3 == 0) {
            ch[n++] = (BtChange){.rowid = id, .del = true};
            version[id] = 0;
        } else if (id % 5 == 0) {
            upsert(n++, id);
        }
    }
    uint64_t since = v.gen;
    commit(p, &v, &t, n);
    verify(p, &v, &t, since);
    uint32_t pages = v.page_count;
    pager_close(p);
    pager_view_free(&v);

    /* reopen; freed pages get reused */
    p = pager_open(path, err, sizeof err);
    CHECK(p && pager_lock(p, 0) && pager_read_newest(p, &v));
    since = v.gen;
    ch[0] = (BtChange){.rowid = 1, .del = true};
    version[1] = 0;
    commit(p, &v, &t, 1);
    CHECK(v.page_count == pages);
    verify(p, &v, &t, since);
    ScanState s = {0};
    CHECK(bt_get(p, t.root, 2, visit, &s) && s.count == 1 && s.bad == 0);
    CHECK(bt_get(p, t.root, 1, visit, &s) && s.count == 1);
    CHECK(bt_get(p, t.root, N + 5, visit, &s) && s.count == 1);

    /* one change in a big tree: nearly everything is reported as kept */
    since = v.gen;
    upsert(0, 2500);
    commit(p, &v, &t, 1);
    s = (ScanState){0};
    BtDelta cb = {.row = visit, .keep = keep, .ud = &s};
    CHECK(bt_delta(p, &t, since, &cb) && s.count < 200 && s.kept > 3000);

    /* random batches */
    srand(7);
    for (int round = 0; round < 150; round++) {
        int64_t lo = 1 + rand() % N, step = 1 + rand() % (round % 3 ? 3 : 200);
        int del = rand() % 3;
        size_t max = (size_t)(rand() % 2 ? 1 + rand() % 5 : rand() % 1500);
        n = 0;
        for (int64_t id = lo; id <= N && n < max; id += step) {
            if (del == 0 || (del == 1 && rand() % 2)) {
                ch[n++] = (BtChange){.rowid = id, .del = true};
                version[id] = 0;
            } else {
                upsert(n++, id);
            }
        }
        since = v.gen;
        commit(p, &v, &t, n);
        verify(p, &v, &t, since);
        verify_each(p, &t);
    }

    /* delete everything */
    n = 0;
    for (int64_t id = 1; id <= N; id++) {
        if (version[id]) ch[n++] = (BtChange){.rowid = id, .del = true};
        version[id] = 0;
    }
    commit(p, &v, &t, n);
    CHECK(t.root == 0 && t.rows == 0);
    verify_each(p, &t);

    /* some rows after the other from the front: the last page, written long
     * ago, is the whole tree one day */
    for (int step = 3; step <= 60; step++) {
        n = 0;
        for (int64_t id = 1; id <= 100; id++) upsert(n++, id);
        commit(p, &v, &t, n);
        for (int64_t id = 1; id <= 100; id += step) {
            n = 0;
            for (int64_t k = id; k < id + step && k <= 100; k++) {
                ch[n++] = (BtChange){.rowid = k, .del = true};
                version[k] = 0;
            }
            since = v.gen;
            commit(p, &v, &t, n);
            verify(p, &v, &t, since);
        }
    }
    pager_close(p);
    pager_view_free(&v);
    for (int i = 0; i < N; i++) free(bufs[i]);
    unlink(path);
    return failures ? 1 : 0;
}
