/* A keyword index as bytes in the file: see fts_file.h. */
#include "fts_file.h"

#include <stdlib.h>
#include <string.h>

#include "fts_index_int.h"
#include "strbuf.h"

#define FTS_FILE_MAGIC 0x31535446u /* "FTS1" */
enum { FOOT = 64, RECORD = 24 };

/* ---- writing ---- */

static void put_varint(StrBuf *sb, uint32_t v) {
    while (v >= 128) {
        sb_putc(sb, (char)(v | 128));
        v >>= 7;
    }
    sb_putc(sb, (char)v);
}

static int by_key(const void *x, const void *y) {
    const Posting *a = *(Posting *const *)x, *b = *(Posting *const *)y;
    const size_t n = a->len < b->len ? a->len : b->len;
    const int c = memcmp(a->key, b->key, n);
    return c ? c : (a->len > b->len) - (a->len < b->len);
}

/* Per term the places of its occurrences, row by row: those of term id are
 * at[first[id]] … (first has one more). */
static uint32_t *places_of(const FtsIndex *ix, size_t *first) {
    const size_t w = (size_t)ix->ncols + 1;
    for (size_t s = 0; s < ix->slots.n; s++) {
        if (!ix->slots.row[s]) continue;
        const size_t *cs = ix->cs.items + s * w;
        for (size_t k = cs[0]; k < cs[ix->ncols]; k++) first[ix->ids.items[k] + 1]++;
    }
    for (size_t i = 0; i < ix->byid.len; i++) first[i + 1] += first[i];
    uint32_t *at = xmalloc(sizeof *at * (first[ix->byid.len] + 1));
    size_t *next = xmalloc(sizeof *next * (ix->byid.len + 1));
    memcpy(next, first, sizeof *next * (ix->byid.len + 1));
    for (size_t s = 0; s < ix->slots.n; s++) {
        if (!ix->slots.row[s]) continue;
        const size_t *cs = ix->cs.items + s * w;
        for (size_t k = cs[0]; k < cs[ix->ncols]; k++) at[next[ix->ids.items[k]]++] = (uint32_t)(k - cs[0]);
    }
    free(next);
    return at;
}

bool fts_encode(const FtsIndex *ix, BlobOut *o) {
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
    (void)ix, (void)o;
    return false;
#else
    if (ix->tf_full || ix->cold || ix->slots.live > UINT32_MAX / 2 || ix->ncols > 1 << 15) return false;
    const size_t w = (size_t)ix->ncols + 1;
    uint32_t *no = xmalloc(sizeof *no * (ix->slots.n + 1)); /* slot → row number */
    uint32_t n = 0, width = 2;
    for (size_t s = 0; s < ix->slots.n; s++) {
        no[s] = n;
        if (!ix->slots.row[s]) continue;
        n++;
        const size_t *cs = ix->cs.items + s * w;
        for (int c = 0; c < ix->ncols; c++) {
            if (cs[c + 1] - cs[c] > UINT16_MAX) width = 4;
        }
    }
    uint64_t at = 0;
    for (int c = 0; c < ix->ncols; c++) {
        for (size_t s = 0; s < ix->slots.n; s++) {
            if (!ix->slots.row[s]) continue;
            const size_t *cs = ix->cs.items + s * w;
            const uint32_t len = (uint32_t)(cs[c + 1] - cs[c]);
            blob_put(o, &len, width);
        }
    }
    at += (uint64_t)n * width * (uint64_t)ix->ncols;
    uint64_t foot[8] = {0};
    foot[4] = at;
    for (size_t s = 0; s < ix->slots.n; s++) {
        if (ix->slots.row[s]) blob_put(o, &ix->slots.row[s]->rowid, 8);
    }
    at += 8 * (uint64_t)n;
    Posting **terms = xmalloc(sizeof *terms * (ix->byid.len + 1));
    size_t m = 0;
    for (size_t i = 0; i < ix->byid.len; i++) {
        if (ix->byid.items[i]->n) terms[m++] = ix->byid.items[i]; /* (words that no row holds any more stay in memory) */
    }
    if (m > 1) qsort(terms, m, sizeof *terms, by_key);
    size_t *first = xcalloc(ix->byid.len + 1, sizeof *first);
    uint32_t *places = places_of(ix, first);
    StrBuf words, records, rows, spots;
    sb_init(&words), sb_init(&records), sb_init(&rows), sb_init(&spots);
    bool ok = true;
    for (size_t i = 0; i < m && ok; i++) {
        const Posting *p = terms[i];
        sb_clear(&rows), sb_clear(&spots);
        uint32_t before = 0;
        const uint32_t *x = places + first[p->id];
        for (uint32_t k = 0; k < p->n; k++) {
            const uint32_t row = no[p->pos[k]], tf = p->tf[k];
            put_varint(&rows, (row - before) << 1 | (tf > 1));
            if (tf > 1) put_varint(&rows, tf);
            before = row;
            for (uint32_t j = 0, last = 0; j < tf; j++, x++) {
                put_varint(&spots, *x - last);
                last = *x;
            }
        }
        ok = words.len + p->len < UINT32_MAX && rows.len < UINT32_MAX && spots.len < UINT32_MAX &&
             x == places + first[p->id + 1] && blob_ok(o);
        const uint32_t r[4] = {p->n, (uint32_t)rows.len, (uint32_t)spots.len, (uint32_t)words.len};
        sb_append(&records, (const char *)&at, 8);
        sb_append(&records, (const char *)r, 16);
        sb_append(&words, p->key, p->len);
        blob_put(o, rows.buf, rows.len);
        blob_put(o, spots.buf, spots.len);
        at += rows.len + spots.len;
    }
    const uint32_t end[4] = {0, 0, 0, (uint32_t)words.len};
    sb_append(&records, (const char *)&at, 8);
    sb_append(&records, (const char *)end, 16);
    foot[5] = at;
    blob_put(o, words.buf, words.len);
    foot[6] = at + words.len;
    blob_put(o, records.buf, records.len);
    const uint32_t head[6] = {FTS_FILE_MAGIC, (uint32_t)ix->ncols, n, (uint32_t)m, width, 0};
    memcpy(foot, head, sizeof head);
    foot[3] = (uint64_t)ix->ntok;
    blob_put(o, foot, sizeof foot);
    sb_free(&words), sb_free(&records), sb_free(&rows), sb_free(&spots);
    free(places);
    free(first);
    free(terms);
    free(no);
    return ok;
#endif
}

/* ---- reading ---- */

void fts_file_free(FtsFile *f) {
    if (!f) return;
    free(f->len);
    free(f->lens);
    free(f);
}

uint32_t fts_file_len(const FtsFile *f, uint32_t row, uint32_t c) {
    if (!f->lens) return f->len[row];
    const size_t i = (size_t)c * f->nrows + row;
    return f->width == 2 ? ((const uint16_t *)f->lens)[i] : ((const uint32_t *)f->lens)[i];
}

FtsFile *fts_file_open(Pager *p, PageNo root, uint64_t len) {
    uint64_t foot[8];
    uint32_t h[6];
    if (len < FOOT || !blob_read(p, root, len - FOOT, FOOT, foot)) return NULL;
    memcpy(h, foot, sizeof h);
    if (h[0] != FTS_FILE_MAGIC || !h[1] || h[1] > 1 << 15 || h[2] > UINT32_MAX / 2 || (h[4] != 2 && h[4] != 4)) return NULL;
    const uint64_t lens = (uint64_t)h[1] * h[2] * h[4];
    if (foot[4] != lens || foot[5] < lens + 8 * (uint64_t)h[2] || foot[6] < foot[5] || foot[6] - foot[5] > UINT32_MAX ||
        foot[6] + RECORD * ((uint64_t)h[3] + 1) + FOOT != len) {
        return NULL;
    }
    FtsFile *f = xcalloc(1, sizeof *f);
    *f = (FtsFile){.p = p, .root = root, .ncols = h[1], .nrows = h[2], .nterms = h[3], .width = h[4], .ntok = foot[3],
                   .at_rowids = foot[4], .at_words = foot[5], .at_terms = foot[6]};
    f->lens = xmalloc((size_t)lens + 1);
    f->len = xmalloc(sizeof *f->len * ((size_t)f->nrows + 1));
    if (!blob_read(p, root, 0, (size_t)lens, f->lens)) {
        fts_file_free(f);
        return NULL;
    }
    uint64_t all = 0;
    for (uint32_t r = 0; r < f->nrows; r++) {
        uint32_t sum = 0;
        for (uint32_t c = 0; c < f->ncols; c++) sum += fts_file_len(f, r, c);
        f->len[r] = sum;
        all += sum;
    }
    if (f->ncols == 1) {
        free(f->lens);
        f->lens = NULL;
    }
    if (all == f->ntok) return f;
    fts_file_free(f);
    return NULL;
}

bool fts_file_rowid(const FtsFile *f, uint32_t row, int64_t *rowid) {
    return blob_read(f->p, f->root, f->at_rowids + 8 * (uint64_t)row, 8, rowid);
}

bool fts_file_rowids(const FtsFile *f, int64_t *all) { return blob_read(f->p, f->root, f->at_rowids, 8 * (size_t)f->nrows, all); }

bool fts_file_rank(const FtsFile *f, int64_t rowid, uint32_t *rank) {
    uint32_t lo = 0, hi = f->nrows;
    while (lo < hi) {
        const uint32_t mid = lo + (hi - lo) / 2;
        int64_t x;
        if (!fts_file_rowid(f, mid, &x)) return false;
        if (x < rowid) lo = mid + 1;
        else hi = mid;
    }
    *rank = lo;
    return true;
}

uint8_t *fts_file_all(const FtsFile *f, uint64_t *from) {
    *from = f->at_rowids + 8 * (uint64_t)f->nrows;
    const size_t n = (size_t)(f->at_terms + RECORD * ((uint64_t)f->nterms + 1) - *from);
    uint8_t *all = xmalloc(n + 1);
    if (blob_read(f->p, f->root, *from, n, all)) return all;
    free(all);
    return NULL;
}

/* n bytes from `at` of a word's data, words or records: in f->all, or read
 * into *own (malloc'd, the caller's). NULL if they cannot be read. */
static const uint8_t *data_at(const FtsFile *f, uint64_t at, size_t n, uint8_t **own) {
    *own = NULL;
    if (f->all) {
        const uint64_t end = f->at_terms + RECORD * ((uint64_t)f->nterms + 1);
        return at >= f->all_from && at + n <= end ? f->all + (at - f->all_from) : NULL;
    }
    *own = xmalloc(n + 1);
    if (blob_read(f->p, f->root, at, n, *own)) return *own;
    free(*own);
    *own = NULL;
    return NULL;
}

/* … into out. */
static bool data_into(const FtsFile *f, uint64_t at, size_t n, void *out) {
    if (!f->all) return blob_read(f->p, f->root, at, n, out);
    uint8_t *own;
    const uint8_t *p = data_at(f, at, n, &own);
    if (p) memcpy(out, p, n);
    return p != NULL;
}

typedef struct Record {
    uint64_t at;
    uint32_t rows, row_bytes, place_bytes, word;
} Record;

static bool record(const FtsFile *f, uint32_t no, Record *r) {
    char b[RECORD];
    if (!data_into(f, f->at_terms + RECORD * (uint64_t)no, RECORD, b)) return false;
    memcpy(&r->at, b, 8);
    memcpy(&r->rows, b + 8, 16);
    return true;
}

/* Where the bytes of word no are. */
static bool word_at(const FtsFile *f, uint32_t no, Record *r, uint32_t *len) {
    Record next;
    if (!record(f, no, r) || !record(f, no + 1, &next)) return false;
    *len = next.word - r->word;
    return next.word >= r->word && f->at_words + next.word <= f->at_terms;
}

bool fts_file_find(const FtsFile *f, const char *key, size_t len, uint32_t *no) {
    uint32_t lo = 0, hi = f->nterms;
    char *buf = xmalloc(len + 1);
    bool ok = true;
    while (lo < hi && ok) {
        const uint32_t mid = lo + (hi - lo) / 2;
        Record r;
        uint32_t wl;
        ok = word_at(f, mid, &r, &wl);
        if (!ok) break;
        const size_t n = wl < len ? wl : len;
        ok = blob_read(f->p, f->root, f->at_words + r.word, n, buf);
        if (!ok) break;
        const int c = memcmp(buf, key, n);
        if (c < 0 || (c == 0 && wl < len)) lo = mid + 1;
        else hi = mid;
    }
    free(buf);
    *no = lo;
    return ok;
}

bool fts_file_word(const FtsFile *f, uint32_t no, FtsWord *w) {
    Record r = {0};
    memset(w, 0, sizeof *w);
    if (no >= f->nterms || !word_at(f, no, &r, &w->len)) return false;
    if (r.rows > f->nrows || r.row_bytes < r.rows || r.at + r.row_bytes + r.place_bytes > f->at_words) return false;
    w->at = r.at, w->rows = r.rows, w->row_bytes = r.row_bytes, w->place_bytes = r.place_bytes;
    w->key = xmalloc((size_t)w->len + 1);
    w->key[w->len] = 0;
    if (data_into(f, f->at_words + r.word, w->len, w->key)) return true;
    free(w->key);
    w->key = NULL;
    return false;
}

/* The next varint; false at the end of the bytes or if it is too long. */
static inline bool get_varint(const uint8_t **p, const uint8_t *end, uint32_t *v) {
    if (*p < end && **p < 128) {
        *v = *(*p)++;
        return true;
    }
    uint64_t x = 0;
    for (int shift = 0; shift < 35 && *p < end; shift += 7) {
        const uint8_t b = *(*p)++;
        x |= (uint64_t)(b & 127) << shift;
        if (b < 128) {
            *v = (uint32_t)x;
            return x <= UINT32_MAX;
        }
    }
    return false;
}

bool fts_file_rows(const FtsFile *f, const FtsWord *w, uint32_t *rows, uint16_t *often) {
    uint8_t *own;
    const uint8_t *p = data_at(f, w->at, w->row_bytes, &own), *end = p ? p + w->row_bytes : NULL;
    bool ok = p != NULL;
    uint64_t row = 0;
    for (uint32_t i = 0; i < w->rows && ok; i++) {
        uint32_t v = 0, tf = 1;
        ok = get_varint(&p, end, &v) && (!(v & 1) || get_varint(&p, end, &tf)) && tf && tf <= UINT16_MAX;
        ok = ok && (i == 0 || v > 1); /* ascending */
        row += v >> 1;
        ok = ok && row < f->nrows;
        rows[i] = (uint32_t)row;
        often[i] = (uint16_t)tf;
    }
    ok = ok && p == end;
    free(own);
    return ok;
}

bool fts_file_places(const FtsFile *f, const FtsWord *w, const uint16_t *often, uint32_t *first, uint32_t **places) {
    uint64_t n = 0;
    for (uint32_t i = 0; i < w->rows; i++) {
        first[i] = (uint32_t)n;
        n += often[i];
    }
    first[w->rows] = (uint32_t)n;
    *places = NULL;
    if (n > w->place_bytes) return false;
    uint8_t *own;
    uint32_t *out = xmalloc(sizeof *out * ((size_t)n + 1));
    const uint8_t *p = data_at(f, w->at + w->row_bytes, w->place_bytes, &own), *end = p ? p + w->place_bytes : NULL;
    bool ok = p != NULL;
    for (uint32_t i = 0; i < w->rows && ok; i++) {
        uint32_t last = 0;
        for (uint32_t k = first[i]; k < first[i + 1] && ok; k++) {
            uint32_t v = 0;
            ok = get_varint(&p, end, &v);
            out[k] = last += v;
        }
    }
    ok = ok && p == end;
    free(own);
    if (ok) {
        *places = out;
        return true;
    }
    free(out);
    return false;
}
