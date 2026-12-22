/* Unique-key lookups kept on the tables: see keyidx.h. */
#include "keyidx.h"

#include <string.h>

#include "eval.h"
#include "exec_int.h"
#include "util.h"

bool keys_equal(const Table *t, const Value *a, const Value *b, const TableKey *k) {
    for (int j = 0; j < k->n; j++) {
        Value x = a[k->cols[j]], y = b[k->cols[j]];
        if (x.type == VT_NULL || y.type == VT_NULL) return false; /* NULLs are distinct */
        if (value_compare_coll(x, y, key_coll(t, k, j)) != 0) return false; /* (NOCASE: 'A' = 'a') */
    }
    return true;
}

bool key_bytes(StrBuf *out, const Table *t, const TableKey *key, const Value *vals) {
    Value parts[key->n > 0 ? key->n : 1];
    char *folded[key->n > 0 ? key->n : 1];
    for (int j = 0; j < key->n; j++) {
        parts[j] = vals[key->cols[j]];
        folded[j] = NULL;
        if (parts[j].type == VT_NULL) {
            for (int x = 0; x < j; x++) free(folded[x]);
            return false; /* NULLs never clash */
        }
        int coll = key_coll(t, key, j);
        if (coll && parts[j].type == VT_TEXT) { /* the collation's form: equal keys hash alike */
            Value p = parts[j];
            uint32_t n = p.n;
            if (coll == COLL_RTRIM) {
                while (n && p.u.s[n - 1] == ' ') n--;
                parts[j] = v_text(p.u.s, n);
            } else {
                folded[j] = xmalloc((size_t)n + 1);
                for (uint32_t i = 0; i < n; i++) {
                    char c = p.u.s[i];
                    folded[j][i] = c >= 'A' && c <= 'Z' ? (char)(c + 32) : c;
                }
                parts[j] = v_text(folded[j], n);
            }
        }
    }
    distinct_key(out, parts, key->n);
    for (int j = 0; j < key->n; j++) free(folded[j]);
    return true;
}

enum { KEYIDX_MIN_ROWS = 64 }; /* (smaller tables: a scan is as fast) */

/* The rows after the first ki->nrows into ki. */
static void index_rows(const Table *t, const TableKey *key, KeyIdx *ki) {
    StrBuf sb;
    sb_init(&sb);
    for (size_t r = ki->nrows; r < t->rows.len; r++) {
        Row *row = t->rows.items[r];
        sb_clear(&sb);
        if (key_bytes(&sb, t, key, row->vals)) hm_put(&ki->map, sb.buf, sb.len, row);
    }
    sb_free(&sb);
    ki->nrows = t->rows.len;
}

/* Key k's lookup, caught up with the table (rebuilt if stale); NULL for
 * small tables, or when building it would not pay (many: it will). */
static KeyIdx *key_index(Table *t, const TableKey *key, bool many) {
    if (t->rows.len < KEYIDX_MIN_ROWS) return NULL;
    KeyIdx *ki = NULL;
    for (int i = 0; i < t->nkeyidx && !ki; i++) {
        if (t->keyidx[i].seq == key->seq) ki = &t->keyidx[i];
    }
    if (!ki) {
        t->keyidx = xrealloc(t->keyidx, sizeof(KeyIdx) * (size_t)(t->nkeyidx + 1));
        ki = &t->keyidx[t->nkeyidx++];
        memset(ki, 0, sizeof *ki);
        hm_init(&ki->map, false);
        ki->seq = key->seq;
        ki->version = UINT64_MAX; /* (not valid yet: no table reaches this version) */
    }
    if (ki->version != t->version || ki->nrows > t->rows.len) {
        /* stale: rebuild only if the last build paid off (8+ lookups), or
         * after as many scans instead as a build costs */
        if (!many && t->ki_built && t->ki_hits < 8 && t->ki_declined < 32) {
            t->ki_declined++;
            return NULL;
        }
        t->ki_built = true;
        t->ki_hits = 0;
        t->ki_declined = 0;
        hm_free(&ki->map);
        hm_init(&ki->map, false);
        ki->nrows = 0;
        ki->version = t->version;
    }
    index_rows(t, key, ki);
    t->ki_hits++;
    return ki;
}

Row *key_find(Table *t, const TableKey *key, const Value *vals, bool many, bool *used) {
    KeyIdx *ki = key_index(t, key, many);
    *used = ki != NULL;
    if (!ki) return NULL;
    StrBuf sb;
    sb_init(&sb);
    void *hit = NULL;
    if (key_bytes(&sb, t, key, vals)) hm_get(&ki->map, sb.buf, sb.len, &hit);
    sb_free(&sb);
    return hit && keys_equal(t, ((Row *)hit)->vals, vals, key) ? hit : NULL;
}

long rowid_position(const Table *t, int64_t rowid) {
    size_t lo = 0, hi = t->rows.len;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (t->rows.items[mid]->rowid < rowid) lo = mid + 1;
        else hi = mid;
    }
    return lo < t->rows.len && t->rows.items[lo]->rowid == rowid ? (long)lo : -1;
}

long row_position(const Table *t, const Row *row) {
    const long at = t->unsorted ? -1 : rowid_position(t, row->rowid);
    if (at >= 0 && t->rows.items[at] == row) return at;
    for (size_t r = 0; r < t->rows.len; r++) {
        if (t->rows.items[r] == row) return (long)r;
    }
    return -1;
}

/* ---- rows changed in place, deleted or moved ---- */

/* The key ki belongs to (NULL: an index on expressions, xindex.c's). */
static const TableKey *key_of(const Table *t, const KeyIdx *ki) {
    for (size_t k = 0; k < t->keys.len; k++) {
        if (t->keys.items[k].seq == ki->seq) return &t->keys.items[k];
    }
    return NULL;
}

/* m changed rows are worth following (else the lookup is made again when
 * it is wanted). */
static bool worth(const KeyIdx *ki, size_t m) { return m <= 64 || m < ki->nrows / 16; }

static void take_out(KeyIdx *ki, const Table *t, const TableKey *key, const Row *old, StrBuf *sb) {
    void *hit = NULL;
    sb_clear(sb);
    if (key_bytes(sb, t, key, old->vals) && hm_get(&ki->map, sb->buf, sb->len, &hit) && hit == old) {
        hm_remove(&ki->map, sb->buf, sb->len, NULL);
    }
}

void keys_out(Table *t, uint64_t v, const size_t *pos, Row *const *old, Row *const *fresh, size_t m) {
    StrBuf sb;
    sb_init(&sb);
    for (int i = 0; i < t->nkeyidx; i++) {
        KeyIdx *ki = &t->keyidx[i];
        const TableKey *key = ki->version == v && worth(ki, m) ? key_of(t, ki) : NULL;
        for (size_t j = 0; key && j < m; j++) { /* (all old keys out first: a row may take another's) */
            if (!fresh[j] || pos[j] >= ki->nrows || keys_equal(t, old[j]->vals, fresh[j]->vals, key)) continue;
            take_out(ki, t, key, old[j], &sb);
        }
    }
    sb_free(&sb);
}

void keys_in(Table *t, uint64_t v, const size_t *pos, Row *const *fresh, size_t m) {
    StrBuf sb;
    sb_init(&sb);
    for (int i = 0; i < t->nkeyidx; i++) {
        KeyIdx *ki = &t->keyidx[i];
        const TableKey *key = ki->version == v && worth(ki, m) ? key_of(t, ki) : NULL;
        if (!key) continue;
        for (size_t j = 0; j < m; j++) {
            if (!fresh[j] || pos[j] >= ki->nrows) continue;
            sb_clear(&sb);
            if (key_bytes(&sb, t, key, fresh[j]->vals)) hm_put(&ki->map, sb.buf, sb.len, fresh[j]);
        }
        ki->version = t->version;
    }
    sb_free(&sb);
}

void keys_deleted(Table *t, uint64_t v, const size_t *pos, Row *const *old, size_t m) {
    StrBuf sb;
    sb_init(&sb);
    for (int i = 0; i < t->nkeyidx; i++) {
        KeyIdx *ki = &t->keyidx[i];
        if (ki->version != v) continue;
        const TableKey *key = worth(ki, m) ? key_of(t, ki) : NULL;
        if (!key) {
            ki->version = UINT64_MAX; /* (left behind) */
            continue;
        }
        const size_t had = ki->nrows;
        for (size_t j = 0; j < m; j++) {
            if (pos[j] >= had) continue;
            take_out(ki, t, key, old[j], &sb);
            ki->nrows--;
        }
    }
    sb_free(&sb);
}

void keys_settle(Table *t) {
    for (int i = 0; i < t->nkeyidx; i++) {
        KeyIdx *ki = &t->keyidx[i];
        if (ki->version != t->version || ki->nrows >= t->rows.len) continue;
        const TableKey *key = worth(ki, t->rows.len - ki->nrows) ? key_of(t, ki) : NULL;
        if (key) index_rows(t, key, ki);
        else ki->version = UINT64_MAX; /* (which rows it holds would be unknown) */
    }
}

void keys_carry(Table *t, uint64_t v) {
    for (int i = 0; i < t->nkeyidx; i++) {
        KeyIdx *ki = &t->keyidx[i];
        if (ki->version == v && ki->nrows <= t->rows.len) ki->version = t->version;
    }
}
