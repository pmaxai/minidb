#include "blob.h"

#include "util.h"

#include <stdlib.h>
#include <string.h>

enum { PIECE = 4064 }; /* (the most a leaf holds in one cell is 4066) */

bool blob_write(Pager *p, const void *data, size_t len, BtTree *out) {
    size_t n = (len + PIECE - 1) / PIECE;
    BtChange *ch = xmalloc(sizeof *ch * (n + 1));
    for (size_t i = 0; i < n; i++) {
        size_t at = i * PIECE;
        ch[i] = (BtChange){(int64_t)i, false, (const uint8_t *)data + at, (uint32_t)(len - at < PIECE ? len - at : PIECE)};
    }
    BtTree none = {0, pager_next_gen(p), 0};
    bool ok = bt_apply(p, &none, ch, n, NULL, out);
    free(ch);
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
