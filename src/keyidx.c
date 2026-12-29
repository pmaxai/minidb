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

static uint64_t mix(uint64_t h) {
    h ^= h >> 33;
    h *= 0xFF51AFD7ED558CCDULL;
    h ^= h >> 33;
    h *= 0xC4CEB9FE1A85EC53ULL;
    return h ^ (h >> 33);
}

uint64_t int_hash(int64_t i) { return mix((uint64_t)i ^ 0x9E3779B97F4A7C15ULL); }

/* A text's bytes in the form its collation compares. */
static uint64_t text_hash(const char *s, size_t n, int coll) {
    if (coll == COLL_RTRIM) {
        while (n && s[n - 1] == ' ') n--;
    }
    if (coll != COLL_NOCASE || !n) return hash_bytes(s, n);
    char few[256], *low = n <= sizeof few ? few : xmalloc(n);
    for (size_t i = 0; i < n; i++) low[i] = s[i] >= 'A' && s[i] <= 'Z' ? (char)(s[i] + 32) : s[i];
    const uint64_t h = hash_bytes(low, n);
    if (low != few) free(low);
    return h;
}

bool key_hash(const Table *t, const TableKey *key, const Value *vals, uint64_t *h) {
    uint64_t all = 0;
    for (int j = 0; j < key->n; j++) {
        const Value v = vals[key->cols[j]];
        uint64_t x = 0;
        int64_t i;
        switch (v.type) {
        case VT_NULL: return false; /* NULLs never clash */
        case VT_INT:
        case VT_REAL:
            if (intset_key(v.type == VT_INT, v.u.i, v.type == VT_REAL, v.u.r, &i)) { /* (1 = 1.0) */
                x = int_hash(i);
            } else {
                memcpy(&x, &v.u.r, sizeof x);
                x = mix(x);
            }
            break;
        case VT_TEXT: x = text_hash(v.u.s, v.n, key_coll(t, key, j)); break;
        case VT_BLOB: x = ~hash_bytes(v.u.s, v.n); break;
        case VT_VECTOR: x = hash_bytes(v.u.v, sizeof(float) * v.n) + 1; break;
        }
        all = j ? mix(all + 0x9E3779B97F4A7C15ULL) ^ x : x;
    }
    *h = all;
    return true;
}

/* ---- the table of slots ---- */

/* The slot of the row with key vals, else the empty one where it goes. */
static size_t find_slot(const Table *t, const TableKey *key, const KeyIdx *ki, const Value *vals, uint64_t h) {
    size_t i = h & (ki->cap - 1);
    while (ki->slot[i].row && !(ki->slot[i].h == h && keys_equal(t, ki->slot[i].row->vals, vals, key))) i = (i + 1) & (ki->cap - 1);
    return i;
}

/* Room for n rows (at most half of the slots are taken). */
static void reserve(KeyIdx *ki, size_t n) {
    size_t cap = ki->cap ? ki->cap : 128;
    while (cap < 2 * n) cap *= 2;
    if (cap == ki->cap) return;
    KeySlot *was = ki->slot;
    ki->slot = xcalloc(cap, sizeof *ki->slot);
    for (size_t x = 0; x < ki->cap; x++) {
        if (!was[x].row) continue;
        size_t i = was[x].h & (cap - 1);
        while (ki->slot[i].row) i = (i + 1) & (cap - 1);
        ki->slot[i] = was[x];
    }
    free(was);
    ki->cap = cap;
}

static void put(const Table *t, const TableKey *key, KeyIdx *ki, Row *row, uint64_t h) {
    if (2 * (ki->n + 1) > ki->cap) reserve(ki, ki->n + 1);
    KeySlot *s = &ki->slot[find_slot(t, key, ki, row->vals, h)];
    ki->n += !s->row;
    *s = (KeySlot){h, row};
}

/* Takes slot i out: later ones of its run move up. */
static void empty_slot(KeyIdx *ki, size_t i) {
    const size_t mask = ki->cap - 1;
    for (size_t j = (i + 1) & mask; ki->slot[j].row; j = (j + 1) & mask) {
        const size_t home = ki->slot[j].h & mask;
        if (((j - home) & mask) < ((j - i) & mask)) continue; /* (it may not stand before its first place) */
        ki->slot[i] = ki->slot[j];
        i = j;
    }
    ki->slot[i].row = NULL;
    ki->n--;
}

static void clear(KeyIdx *ki) {
    free(ki->slot);
    ki->slot = NULL;
    ki->cap = ki->n = ki->nrows = 0;
}

void keyidx_free(KeyIdx *ki) {
    clear(ki);
    hm_free(&ki->map);
}

enum { KEYIDX_MIN_ROWS = ROWS_FROM(64) }; /* (smaller tables: a scan is as fast) */

/* The rows after the first ki->nrows into ki. */
static void index_rows(const Table *t, const TableKey *key, KeyIdx *ki) {
    enum { AHEAD = 16 };
    const size_t n = t->rows.len;
    reserve(ki, n);
    uint64_t h[AHEAD];
    bool in[AHEAD];
    for (size_t r = ki->nrows; r < n;) { /* (hashes first, their slots on the way from memory meanwhile) */
        const size_t m = n - r < AHEAD ? n - r : AHEAD;
        for (size_t j = 0; j < m; j++) {
            if (r + j + AHEAD < n) __builtin_prefetch(t->rows.items[r + j + AHEAD]->vals);
            in[j] = key_hash(t, key, t->rows.items[r + j]->vals, &h[j]);
            if (in[j]) __builtin_prefetch(&ki->slot[h[j] & (ki->cap - 1)], 1);
        }
        for (size_t j = 0; j < m; j++) {
            if (in[j]) put(t, key, ki, t->rows.items[r + j], h[j]);
        }
        r += m;
    }
    ki->nrows = n;
}

static KeyIdx *new_index(Table *t, uint64_t seq) {
    t->keyidx = xrealloc(t->keyidx, sizeof(KeyIdx) * (size_t)(t->nkeyidx + 1));
    KeyIdx *ki = &t->keyidx[t->nkeyidx++];
    memset(ki, 0, sizeof *ki);
    hm_init(&ki->map, false);
    ki->seq = seq;
    ki->version = UINT64_MAX; /* (not valid yet: no table reaches this version) */
    return ki;
}

/* Key k's lookup, caught up with the table (rebuilt if stale); NULL for
 * small tables, or when building it would not pay (many: it will). */
static KeyIdx *key_index(Table *t, const TableKey *key, bool many) {
    if (t->rows.len < KEYIDX_MIN_ROWS) return NULL;
    KeyIdx *ki = NULL;
    for (int i = 0; i < t->nkeyidx && !ki; i++) {
        if (t->keyidx[i].seq == key->seq) ki = &t->keyidx[i];
    }
    if (!ki) ki = new_index(t, key->seq);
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
        clear(ki);
        ki->version = t->version;
    }
    index_rows(t, key, ki);
    t->ki_hits++;
    return ki;
}

enum { FOUND_SEQ = 1 << 30 }; /* (no table or index has so many before it) */

void key_of_column(TableKey *k, int *col) { *k = (TableKey){.cols = col, .n = 1, .seq = UINT64_MAX - FOUND_SEQ + (uint64_t)*col}; }

bool key_found(Table *t, int col) {
    TableKey key;
    key_of_column(&key, &col);
    const size_t n = t->rows.len;
    if (n < KEYIDX_MIN_ROWS) {
        for (size_t i = 1; i < n; i++) {
            for (size_t j = 0; j < i; j++) {
                if (keys_equal(t, t->rows.items[i]->vals, t->rows.items[j]->vals, &key)) return false;
            }
        }
        return true;
    }
    if (rows_threaded) return false; /* (others may be reading the lookups) */
    KeyIdx *ki = NULL;
    for (int i = 0; i < t->nkeyidx && !ki; i++) {
        if (t->keyidx[i].seq == key.seq) ki = &t->keyidx[i];
    }
    if (!ki) ki = new_index(t, key.seq);
    if (ki->version != t->version || ki->nrows > n) {
        clear(ki);
        ki->same = false;
        ki->version = t->version;
    }
    reserve(ki, ki->same ? 0 : n);
    for (; ki->nrows < n && !ki->same; ki->nrows++) {
        Row *r = t->rows.items[ki->nrows];
        uint64_t h;
        if (!key_hash(t, &key, r->vals, &h)) continue;
        KeySlot *s = &ki->slot[find_slot(t, &key, ki, r->vals, h)];
        ki->same = s->row != NULL;
        *s = (KeySlot){h, r};
        ki->n++;
    }
    if (ki->same) { /* (stays so while rows are only added) */
        clear(ki);
        ki->nrows = 0;
    }
    return !ki->same;
}

Row *key_find_hash(Table *t, const TableKey *key, const Value *vals, uint64_t h, bool many, bool *used) {
    KeyIdx *ki = key_index(t, key, many);
    *used = ki != NULL;
    return ki ? ki->slot[find_slot(t, key, ki, vals, h)].row : NULL;
}

Row *key_find(Table *t, const TableKey *key, const Value *vals, bool many, bool *used) {
    uint64_t h;
    if (key_hash(t, key, vals, &h)) return key_find_hash(t, key, vals, h, many, used);
    *used = true; /* (a NULL: no scan finds one either) */
    return NULL;
}

Row *key_find_still(const Table *t, const TableKey *key, const Value *vals, bool *used) {
    uint64_t h;
    *used = false;
    for (int i = 0; i < t->nkeyidx && !*used; i++) {
        const KeyIdx *ki = &t->keyidx[i];
        if (ki->seq != key->seq || ki->version != t->version || ki->nrows != t->rows.len) continue;
        *used = true;
        if (key_hash(t, key, vals, &h)) return ki->slot[find_slot(t, key, ki, vals, h)].row;
    }
    return NULL;
}

void key_fetch(const Table *t, const TableKey *key, uint64_t h, bool row) {
    for (int i = 0; i < t->nkeyidx; i++) {
        const KeyIdx *ki = &t->keyidx[i];
        if (ki->seq != key->seq || !ki->cap) continue;
        const KeySlot *s = &ki->slot[h & (ki->cap - 1)];
        if (!row) __builtin_prefetch(s);
        else if (s->row) __builtin_prefetch(s->row), __builtin_prefetch((const char *)s->row + 64);
        return;
    }
}

/* (Rows with gaps between them, a part of a table, say, as a rule lie about
 * evenly: from the place where the row would be then, in steps that double. A
 * search by halves reads a row far away at each of its steps.) */
size_t rowids_below(const Table *t, int64_t rowid) {
    Row *const *r = t->rows.items;
    const size_t n = t->rows.len;
    if (!n || rowid <= r[0]->rowid) return 0;
    const uint64_t up = (uint64_t)rowid - (uint64_t)r[0]->rowid, all = (uint64_t)r[n - 1]->rowid - (uint64_t)r[0]->rowid;
    if (up > all) return n;
    if (up < n && r[up]->rowid == rowid) return (size_t)up; /* (rowids without gaps) */
    size_t lo = 0, hi = n - 1; /* r[lo] is below, r[hi] is not */
    const size_t at = (size_t)((double)up / (double)all * (double)(n - 1));
    if (at < n && r[at]->rowid < rowid) {
        lo = at;
        for (size_t step = 1; step < hi - lo; step *= 2) {
            if (r[lo + step]->rowid >= rowid) {
                hi = lo + step;
                break;
            }
            lo += step;
        }
    } else if (at < n) {
        hi = at;
        for (size_t step = 1; step < hi - lo; step *= 2) {
            if (r[hi - step]->rowid < rowid) {
                lo = hi - step;
                break;
            }
            hi -= step;
        }
    }
    while (hi - lo > 1) {
        const size_t mid = lo + (hi - lo) / 2;
        if (r[mid]->rowid < rowid) lo = mid;
        else hi = mid;
    }
    return hi;
}

long rowid_position(const Table *t, int64_t rowid) {
    const size_t at = rowids_below(t, rowid);
    return at < t->rows.len && t->rows.items[at]->rowid == rowid ? (long)at : -1;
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

/* Row old leaves; now (NULL: none), with the same key, takes its slot. */
static void take_out(KeyIdx *ki, const Table *t, const TableKey *key, const Row *old, Row *now) {
    uint64_t h;
    if (!ki->cap || !key_hash(t, key, old->vals, &h)) return;
    for (size_t i = h & (ki->cap - 1); ki->slot[i].row; i = (i + 1) & (ki->cap - 1)) {
        if (ki->slot[i].row != old) continue;
        if (now) ki->slot[i].row = now;
        else empty_slot(ki, i);
        return;
    }
}

void keys_out(Table *t, uint64_t v, const size_t *pos, Row *const *old, Row *const *fresh, size_t m) {
    for (int i = 0; i < t->nkeyidx; i++) {
        KeyIdx *ki = &t->keyidx[i];
        const TableKey *key = ki->version == v && worth(ki, m) ? key_of(t, ki) : NULL;
        for (size_t j = 0; key && j < m; j++) { /* (all old keys out first: a row may take another's) */
            if (!fresh[j] || pos[j] >= ki->nrows) continue;
            take_out(ki, t, key, old[j], keys_equal(t, old[j]->vals, fresh[j]->vals, key) ? fresh[j] : NULL);
        }
    }
}

void keys_in(Table *t, uint64_t v, const size_t *pos, Row *const *fresh, size_t m) {
    for (int i = 0; i < t->nkeyidx; i++) {
        KeyIdx *ki = &t->keyidx[i];
        const TableKey *key = ki->version == v && worth(ki, m) ? key_of(t, ki) : NULL;
        if (!key) continue;
        for (size_t j = 0; j < m; j++) {
            if (!fresh[j] || pos[j] >= ki->nrows) continue;
            uint64_t h;
            if (key_hash(t, key, fresh[j]->vals, &h)) put(t, key, ki, fresh[j], h);
        }
        ki->version = t->version;
    }
}

void keys_deleted(Table *t, uint64_t v, const size_t *pos, Row *const *old, size_t m) {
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
            take_out(ki, t, key, old[j], NULL);
            ki->nrows--;
        }
    }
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

void keys_return(Table *to, Table *from) {
    if (to->nkeyidx || !from->nkeyidx || to->seq != from->seq || to->unsorted || from->unsorted || to->rows.len < KEYIDX_MIN_ROWS) return;
    keys_settle(from);
    Row *const *a = to->rows.items, *const *b = from->rows.items;
    const size_t n = to->rows.len, m = from->rows.len, most = 64 + n / 16;
    VEC(Row *) in = {0}, out = {0}; /* rows only the one or the other has */
    for (size_t i = 0, j = 0; (i < n || j < m) && in.len + out.len <= most;) { /* (both in rowid order) */
        if (i < n && j < m && a[i] == b[j]) {
            i++, j++;
            continue;
        }
        const bool same = i < n && j < m && a[i]->rowid == b[j]->rowid;
        const bool add = same || j == m || (i < n && a[i]->rowid < b[j]->rowid);
        if (add) vec_push(&in, a[i++]);
        if (same || !add) vec_push(&out, b[j++]);
    }
    if (in.len + out.len <= most) {
        for (int i = 0; i < from->nkeyidx; i++) {
            KeyIdx *ki = &from->keyidx[i];
            const TableKey *key = ki->version == from->version && ki->nrows == m ? key_of(from, ki) : NULL;
            ki->version = UINT64_MAX; /* (an index on expressions is made again) */
            if (!key) continue;
            for (size_t x = 0; x < out.len; x++) take_out(ki, from, key, out.items[x], NULL);
            for (size_t x = 0; x < in.len; x++) {
                uint64_t h;
                if (key_hash(from, key, in.items[x]->vals, &h)) put(from, key, ki, in.items[x], h);
            }
            ki->nrows = n;
            ki->version = to->version;
        }
        to->keyidx = from->keyidx;
        to->nkeyidx = from->nkeyidx;
        from->keyidx = NULL;
        from->nkeyidx = 0;
    }
    vec_free(&in);
    vec_free(&out);
}
