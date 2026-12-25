#include "blob.h"

#include "util.h"

#include <stdlib.h>
#include <string.h>

enum { PIECE = BLOB_PIECE }; /* (the most a leaf holds in one cell is 4066) */

enum { BATCH = 2048 };  /* pieces handed to the tree at a time */

struct BlobOut {
    Pager *p;
    BtTree tree;
    int64_t done;   /* pieces in the tree */
    uint8_t *buf;   /* BATCH pieces */
    size_t len;     /* bytes in it */
    uint64_t total;
    bool ok;
    bool (*stop)(void *ud);
    void *ud;
};

BlobOut *blob_begin(Pager *p) {
    BlobOut *o = xcalloc(1, sizeof *o);
    o->p = p;
    o->tree = (BtTree){0, pager_next_gen(p), 0};
    o->buf = xmalloc((size_t)BATCH * PIECE);
    o->ok = true;
    return o;
}

void blob_ask(BlobOut *o, bool (*stop)(void *ud), void *ud) {
    o->stop = stop;
    o->ud = ud;
}

bool blob_ok(const BlobOut *o) { return o->ok; }

static void flush(BlobOut *o) {
    BtChange ch[BATCH];
    size_t n = (o->len + PIECE - 1) / PIECE;
    for (size_t i = 0; i < n; i++) {
        size_t at = i * PIECE;
        ch[i] = (BtChange){o->done + (int64_t)i, false, o->buf + at, (uint32_t)(o->len - at < PIECE ? o->len - at : PIECE), false};
    }
    if (n) o->ok = o->ok && bt_apply(o->p, &o->tree, ch, n, NULL, &o->tree);
    o->done += (int64_t)n;
    o->len = 0;
}

void blob_put(BlobOut *o, const void *data, size_t len) {
    const uint8_t *d = data;
    if (o->stop && (o->total + len) >> 20 != o->total >> 20) o->ok = o->ok && !o->stop(o->ud); /* (once per MB) */
    o->total += len;
    if (!o->ok) return;
    while (len) {
        size_t n = (size_t)BATCH * PIECE - o->len;
        if (n > len) n = len;
        memcpy(o->buf + o->len, d, n);
        o->len += n, d += n, len -= n;
        if (o->len == (size_t)BATCH * PIECE) flush(o);
    }
}

bool blob_end(BlobOut *o, BtTree *out, uint64_t *len) {
    flush(o);
    const bool ok = o->ok;
    *out = o->tree;
    *len = o->total;
    free(o->buf);
    free(o);
    return ok;
}

typedef struct Take {
    uint8_t *out;
    size_t skip, left;
} Take;

static bool take_piece(void *ud, int64_t no, const uint8_t *data, uint32_t len) {
    (void)no;
    Take *t = ud;
    if (t->skip > len) return false;
    size_t n = len - t->skip < t->left ? len - t->skip : t->left;
    memcpy(t->out, data + t->skip, n);
    t->out += n;
    t->left -= n;
    t->skip = 0;
    return true;
}

bool blob_read(Pager *p, PageNo root, uint64_t off, size_t len, void *out) {
    if (!len) return true;
    uint64_t first = off / PIECE, last = (off + len - 1) / PIECE;
    Take t = {out, (size_t)(off % PIECE), len};
    return bt_slice(p, root, first, last - first + 1, take_piece, &t) && !t.left;
}

typedef struct Here {
    const uint8_t *data;
    uint32_t len;
} Here;

static bool here(void *ud, int64_t no, const uint8_t *data, uint32_t len) {
    (void)no;
    *(Here *)ud = (Here){data, len};
    return true;
}

const uint8_t *blob_piece(Pager *p, PageNo root, uint64_t no, uint32_t *len) {
    Here h = {0};
    if (!bt_get(p, root, (int64_t)no, here, &h)) return NULL;
    *len = h.len;
    return h.data;
}
