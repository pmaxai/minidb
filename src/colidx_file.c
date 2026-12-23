#include "colidx_file.h"

#include "blob.h"
#include "cacheset.h"
#include "colindex.h"

#include <string.h>

#define COLIDX_FILE_MAGIC 0x31584943u /* "CIX1" */
enum { HEAD = 16 };

static bool encode(const Table *t, const TableKey *k, StrBuf *sb);

bool colidx_encode(const Table *t, const TableKey *k, StrBuf *sb) {
    /* not while another thread reads the table's rows from the file into
     * it (store_ready holds the build lock), and without waiting: whoever
     * holds it may wait for this commit */
    CacheSet *cs = rows_threaded ? cacheset_share((Table *)t) : NULL;
    bool ok = false;
    if (!cs || cache_build_trylock(cs)) {
        ok = encode(t, k, sb);
        if (cs) cache_build_unlock(cs);
    }
    cacheset_release(cs);
    return ok;
}

static bool encode(const Table *t, const TableKey *k, StrBuf *sb) {
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
    (void)t, (void)k, (void)sb;
    return false;
#else
    const ColIndex *ci = colidx_built(t, k);
    if (!ci) return false;
    size_t n = ci->nrows;
    sb_reserve(sb, HEAD + 16 * n + 1);
    char *p = sb->buf + sb->len;
    uint32_t head[2] = {COLIDX_FILE_MAGIC, (uint32_t)ci->col};
    uint64_t rows = n;
    memcpy(p, head, 8);
    memcpy(p + 8, &rows, 8);
    p += HEAD;
    if (n) memcpy(p, ci->pfx, 8 * n);
    p += 8 * n;
    for (size_t i = 0; i < n; i++, p += 8) {
        if (i + 16 < n) __builtin_prefetch(t->rows.items[ci->pos[i + 16]]);
        memcpy(p, &t->rows.items[ci->pos[i]]->rowid, 8);
    }
    /* (in memory equal prefixes are in the order of the whole key; here
     * nothing but the prefix counts) */
    sb->len += HEAD + 16 * n;
    sb->buf[sb->len] = 0;
    return true;
#endif
}

bool colidx_file_open(ColIdxFile *f, Pager *p, PageNo root, uint64_t len, int col) {
    char head[HEAD];
    uint32_t h[2];
    if (len < HEAD || !blob_read(p, root, 0, HEAD, head)) return false;
    memcpy(h, head, 8);
    memcpy(&f->n, head + 8, 8);
    f->p = p;
    f->root = root;
    return h[0] == COLIDX_FILE_MAGIC && h[1] == (uint32_t)col && f->n < (uint64_t)1 << 40 && len == HEAD + 16 * f->n;
}

/* The entries lo to lo + n - 1 (at most NEAR, one read): *pos the first of
 * them past pfx, or lo + n. */
enum { NEAR = 256 };
static bool rank_near(const ColIdxFile *f, uint64_t pfx, bool upto, uint64_t lo, size_t n, uint64_t *pos) {
    uint64_t p[NEAR];
    if (n && !blob_read(f->p, f->root, HEAD + 8 * lo, 8 * n, p)) return false;
    size_t a = 0, b = n;
    while (a < b) {
        const size_t mid = (a + b) / 2;
        if (p[mid] < pfx || (upto && p[mid] == pfx)) a = mid + 1;
        else b = mid;
    }
    *pos = lo + a;
    return true;
}

bool colidx_file_rank(const ColIdxFile *f, uint64_t pfx, bool upto, uint64_t after, uint64_t *pos) {
    uint64_t lo = after, hi = f->n;
    if (after) { /* (the end of a few equal entries) */
        const size_t n = hi - lo < 64 ? (size_t)(hi - lo) : 64;
        if (!rank_near(f, pfx, upto, lo, n, pos)) return false;
        if (*pos < lo + n || lo + n == f->n) return true;
        lo += n;
    }
    while (lo < hi) {
        if (hi - lo <= NEAR) return rank_near(f, pfx, upto, lo, (size_t)(hi - lo), pos);
        uint64_t mid = lo + (hi - lo) / 2, p;
        if (!blob_read(f->p, f->root, HEAD + 8 * mid, 8, &p)) return false;
        if (p < pfx || (upto && p == pfx)) lo = mid + 1;
        else hi = mid;
    }
    *pos = lo;
    return true;
}

bool colidx_file_read(const ColIdxFile *f, uint64_t from, size_t n, uint64_t *pfx, int64_t *rowids) {
    if (from + n > f->n) return false;
    return (!pfx || blob_read(f->p, f->root, HEAD + 8 * from, 8 * n, pfx)) &&
           (!rowids || blob_read(f->p, f->root, HEAD + 8 * (f->n + from), 8 * n, rowids));
}
