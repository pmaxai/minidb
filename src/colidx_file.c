#include "colidx_file.h"

#include "blob.h"
#include "cacheset.h"
#include "colindex.h"
#include "xvals.h"

#include <string.h>

#define COLIDX_FILE_MAGIC 0x32584943u /* "CIX2" */
#define COLIDX_FILE_FIRST 0x31584943u /* "CIX1" */
enum { HEAD1 = 16, HEAD = 24 };

/* The entries of ci (an index of t) from number `from` on, with columns c0
 * and c1 (-1: none) as their items. */
static bool put_entries(const Table *t, const ColIndex *ci, size_t from, int c0, int c1, bool ints, int col, StrBuf *sb) {
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
    (void)t, (void)ci, (void)from, (void)c0, (void)c1, (void)ints, (void)col, (void)sb;
    return false;
#else
    const size_t n = ci->nrows - from;
    const bool two = c1 >= 0, own = ci->key[0] == c0; /* (its prefixes are the first item's) */
    const size_t each = two ? 24 : 16;
    sb_reserve(sb, HEAD + each * n + 1);
    char *p = sb->buf + sb->len, *first = p + HEAD, *second = first + 8 * n, *ids = first + (each - 8) * n;
    bool whole = true, ints2 = true;
    const Row *last = NULL;
    uint64_t before = 0;
    for (size_t i = 0; i < n; i++) {
        if (from + i + 16 < ci->nrows) __builtin_prefetch(t->rows.items[ci->pos[from + i + 16]]);
        const Row *r = t->rows.items[ci->pos[from + i]];
        const uint64_t q = own ? ci->pfx[from + i] : colidx_prefix(r->vals[c0]);
        memcpy(first + 8 * i, &q, 8);
        memcpy(ids + 8 * i, &r->rowid, 8);
        if (!two) continue;
        const uint64_t q1 = colidx_prefix(r->vals[c1]);
        memcpy(second + 8 * i, &q1, 8);
        ints2 = ints2 && (q1 >> 61 != 1 || colidx_value_whole(r->vals[c1]));
        whole = whole && (!last || q != before || value_compare(last->vals[c0], r->vals[c0]) == 0);
        last = r;
        before = q;
    }
    const uint32_t head[2] = {COLIDX_FILE_MAGIC, (uint32_t)col};
    const uint32_t flags[2] = {(ints ? CF_INTS : 0) | (two ? CF_TWO : 0) | (two && whole ? CF_WHOLE : 0) | (two && ints2 ? CF_INTS2 : 0), 0};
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
    const ColIndex *ci = colidx_built(t, k);
    return ci && put_entries(t, ci, 0, k->cols[0], k->n > 1 ? k->cols[1] : -1, ci->ints, k->cols[0], sb);
}

bool colidx_encode_values(const Table *t, uint64_t seq, StrBuf *sb) {
    bool partial;
    const Table *v = xvals_ready(t, seq, &partial);
    const ColIndex *ci = v ? colidx_built(v, &v->indexes.items[0]) : NULL;
    if (!ci) return false;
    size_t from = 0;
    while (partial && from < ci->nrows && !ci->pfx[from]) from++; /* (the rows it does not hold: NULL comes first) */
    const int c0 = partial ? 1 : 0;
    return put_entries(v, ci, from, c0, v->ncols > c0 + 1 ? c0 + 1 : -1, false, COLIDX_VALUES, sb);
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

/* The prefixes that begin at byte `at` of the blob, as far as one of its
 * pieces has them: a … b - 1. */
typedef struct Part {
    const uint8_t *p; /* prefix a */
    uint64_t a, b;
} Part;

static bool part_of(const ColIdxFile *f, uint64_t at, uint64_t i, Part *part) {
    const uint64_t no = (at + 8 * i) / BLOB_PIECE, start = no * BLOB_PIECE;
    uint32_t len;
    const uint8_t *p = blob_piece(f->p, f->root, no, &len);
    if (!p || (at & 7) || at + 8 * i + 8 > start + len) return false;
    part->a = start > at ? (start - at) / 8 : 0;
    part->p = p + (at + 8 * part->a - start);
    part->b = part->a + (start + len - at - 8 * part->a) / 8;
    return true;
}

static inline uint64_t prefix_at(const Part *x, uint64_t i) {
    uint64_t p;
    memcpy(&p, x->p + 8 * (i - x->a), 8);
    return p;
}

/* Is an entry with the prefix p before the place that is looked for? */
static inline bool before(uint64_t p, uint64_t pfx, bool upto) { return p < pfx || (upto && p == pfx); }

/* The first of the entries [lo, hi) that is not before it, hi if all are.
 * near: likely close behind lo. */
static bool rank(const ColIdxFile *f, uint64_t at, uint64_t pfx, bool upto, bool near, uint64_t lo, uint64_t hi, uint64_t *pos) {
    uint64_t step = near ? 1 : 0; /* (grows while it is not found) */
    while (lo < hi) {
        Part x;
        const uint64_t mid = step && step < hi - lo ? lo + step - 1 : lo + (hi - lo) / 2;
        if (!part_of(f, at, mid, &x)) return false;
        uint64_t a = x.a > lo ? x.a : lo, b = x.b < hi ? x.b : hi;
        if (!before(prefix_at(&x, a), pfx, upto)) {
            if (a == lo) break;
            hi = a, step = 0;
        } else if (before(prefix_at(&x, b - 1), pfx, upto)) {
            lo = b;
            if (step) step = step < BLOB_PIECE / 8 ? BLOB_PIECE / 8 : step * 4;
        } else {
            while (a < b) {
                const uint64_t m = (a + b) / 2;
                if (before(prefix_at(&x, m), pfx, upto)) a = m + 1;
                else b = m;
            }
            lo = a;
            break;
        }
    }
    *pos = lo;
    return true;
}

bool colidx_file_rank(const ColIdxFile *f, uint64_t pfx, bool upto, uint64_t after, uint64_t *pos) {
    return rank(f, f->head, pfx, upto, after != 0, after, f->n, pos);
}

bool colidx_file_rank2(const ColIdxFile *f, uint64_t from, uint64_t to, uint64_t pfx, bool upto, uint64_t *pos) {
    return rank(f, f->head + 8 * f->n, pfx, upto, false, from, to, pos);
}

bool colidx_file_read(const ColIdxFile *f, uint64_t from, size_t n, uint64_t *pfx, uint64_t *second, int64_t *rowids) {
    if (from + n > f->n || (second && !(f->flags & CF_TWO))) return false;
    const uint64_t ids = f->head + 8 * f->n * (f->flags & CF_TWO ? 2 : 1);
    return (!pfx || blob_read(f->p, f->root, f->head + 8 * from, 8 * n, pfx)) &&
           (!second || blob_read(f->p, f->root, f->head + 8 * f->n + 8 * from, 8 * n, second)) &&
           (!rowids || blob_read(f->p, f->root, ids + 8 * from, 8 * n, rowids));
}
