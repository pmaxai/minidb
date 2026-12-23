#include "colidx_file.h"

#include "blob.h"
#include "cacheset.h"
#include "colindex.h"

#include <string.h>

#define COLIDX_FILE_MAGIC 0x32584943u /* "CIX2" */
#define COLIDX_FILE_FIRST 0x31584943u /* "CIX1" */
enum { HEAD1 = 16, HEAD = 24 };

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
    const size_t n = ci->nrows;
    const bool two = k->n > 1;
    const size_t each = two ? 24 : 16;
    sb_reserve(sb, HEAD + each * n + 1);
    char *p = sb->buf + sb->len;
    uint64_t *second = (uint64_t *)(void *)(p + HEAD + 8 * n);
    char *ids = p + HEAD + (each - 8) * n;
    bool whole = true;
    const Row *last = NULL;
    if (n) memcpy(p + HEAD, ci->pfx, 8 * n);
    for (size_t i = 0; i < n; i++) {
        if (i + 16 < n) __builtin_prefetch(t->rows.items[ci->pos[i + 16]]);
        const Row *r = t->rows.items[ci->pos[i]];
        memcpy(ids + 8 * i, &r->rowid, 8);
        if (!two) continue;
        const uint64_t q = colidx_prefix(r->vals[k->cols[1]]);
        memcpy(&second[i], &q, 8);
        whole = whole && (!last || ci->pfx[i] != ci->pfx[i - 1] || value_compare(last->vals[k->cols[0]], r->vals[k->cols[0]]) == 0);
        last = r;
    }
    const uint32_t head[2] = {COLIDX_FILE_MAGIC, (uint32_t)ci->col};
    const uint32_t flags[2] = {(ci->ints ? CF_INTS : 0) | (two ? CF_TWO : 0) | (two && whole ? CF_WHOLE : 0), 0};
    const uint64_t rows = n;
    memcpy(p, head, 8);
    memcpy(p + 8, &rows, 8);
    memcpy(p + 16, flags, 8);
    /* (in memory equal prefixes are in the order of the whole key; here
     * nothing but the prefixes count, and that order when no row changed
     * since: colidx_load.c) */
    sb->len += HEAD + each * n;
    sb->buf[sb->len] = 0;
    return true;
#endif
}

bool colidx_file_open(ColIdxFile *f, Pager *p, PageNo root, uint64_t len, int col) {
    char head[HEAD];
    uint32_t h[2];
    if (len < HEAD1 || !blob_read(p, root, 0, len < HEAD ? HEAD1 : HEAD, head)) return false;
    memcpy(h, head, 8);
    memcpy(&f->n, head + 8, 8);
    f->p = p;
    f->root = root;
    f->flags = 0;
    f->head = HEAD1;
    if (h[1] != (uint32_t)col || f->n >= (uint64_t)1 << 40) return false;
    if (h[0] == COLIDX_FILE_FIRST) return len == HEAD1 + 16 * f->n;
    if (h[0] != COLIDX_FILE_MAGIC || len < HEAD) return false;
    memcpy(&f->flags, head + 16, 4);
    f->head = HEAD;
    return len == HEAD + (f->flags & CF_TWO ? 24 : 16) * f->n;
}

/* The entries lo to lo + n - 1 (at most NEAR, one read) of the prefixes that
 * start at byte at: *pos the first of them past pfx, or lo + n. */
enum { NEAR = 256 };
static bool rank_near(const ColIdxFile *f, uint64_t at, uint64_t pfx, bool upto, uint64_t lo, size_t n, uint64_t *pos) {
    uint64_t p[NEAR];
    if (n && !blob_read(f->p, f->root, at + 8 * lo, 8 * n, p)) return false;
    size_t a = 0, b = n;
    while (a < b) {
        const size_t mid = (a + b) / 2;
        if (p[mid] < pfx || (upto && p[mid] == pfx)) a = mid + 1;
        else b = mid;
    }
    *pos = lo + a;
    return true;
}

static bool rank(const ColIdxFile *f, uint64_t at, uint64_t pfx, bool upto, uint64_t lo, uint64_t hi, uint64_t *pos) {
    while (lo < hi) {
        if (hi - lo <= NEAR) return rank_near(f, at, pfx, upto, lo, (size_t)(hi - lo), pos);
        const uint64_t mid = lo + (hi - lo) / 2;
        uint64_t p;
        if (!blob_read(f->p, f->root, at + 8 * mid, 8, &p)) return false;
        if (p < pfx || (upto && p == pfx)) lo = mid + 1;
        else hi = mid;
    }
    *pos = lo;
    return true;
}

bool colidx_file_rank(const ColIdxFile *f, uint64_t pfx, bool upto, uint64_t after, uint64_t *pos) {
    uint64_t lo = after;
    if (after) { /* (the end of a few equal entries) */
        const size_t n = f->n - lo < 64 ? (size_t)(f->n - lo) : 64;
        if (!rank_near(f, f->head, pfx, upto, lo, n, pos)) return false;
        if (*pos < lo + n || lo + n == f->n) return true;
        lo += n;
    }
    return rank(f, f->head, pfx, upto, lo, f->n, pos);
}

bool colidx_file_rank2(const ColIdxFile *f, uint64_t from, uint64_t to, uint64_t pfx, bool upto, uint64_t *pos) {
    return rank(f, f->head + 8 * f->n, pfx, upto, from, to, pos);
}

bool colidx_file_read(const ColIdxFile *f, uint64_t from, size_t n, uint64_t *pfx, int64_t *rowids) {
    if (from + n > f->n) return false;
    const uint64_t ids = f->head + 8 * f->n * (f->flags & CF_TWO ? 2 : 1);
    return (!pfx || blob_read(f->p, f->root, f->head + 8 * from, 8 * n, pfx)) &&
           (!rowids || blob_read(f->p, f->root, ids + 8 * from, 8 * n, rowids));
}
