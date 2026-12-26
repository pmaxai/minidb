/* Set operations by sorting and merging (setops.h). Works in its own
 * malloc'd memory, freed before it returns; the rows stay whose they are. */
#include "setops.h"

#include <stdlib.h>
#include <string.h>

#include "keysort.h"
#include "util.h"

static inline int row_cmp(const SetOrder *o, const Value *a, const Value *b) {
    for (int i = 0; i < o->ncols; i++) {
        if (a[i].type == VT_INT && b[i].type == VT_INT) {
            if (a[i].u.i != b[i].u.i) return a[i].u.i < b[i].u.i ? -1 : 1;
            continue;
        }
        const int c = o->colls[i] ? value_compare_coll(a[i], b[i], o->colls[i]) : value_compare(a[i], b[i]);
        if (c) return c;
    }
    return 0;
}

static const Value *row_vals(const void *ud, uint32_t at) { return ((Value *const *)ud)[at]; }

void rows_sort(const SetOrder *o, Value **rows, size_t n) {
    size_t up = 1;
    while (up < n && row_cmp(o, rows[up - 1], rows[up]) <= 0) up++;
    if (up >= n || !o->ncols) return; /* (they are) */
    KeyAt *a = xmalloc(sizeof *a * n);
    for (size_t i = 0; i < n; i++) a[i].at = (uint32_t)i;
    int *cols = xmalloc(sizeof *cols * (size_t)o->ncols);
    for (int i = 0; i < o->ncols; i++) cols[i] = i;
    key_sort(&(KeySort){.vals = row_vals, .ud = rows, .col = cols, .n = o->ncols, .coll = o->colls}, a, n, false);
    Value **was = xmalloc(sizeof *was * n);
    memcpy(was, rows, sizeof *was * n);
    for (size_t i = 0; i < n; i++) rows[i] = was[a[i].at];
    free(was);
    free(cols);
    free(a);
}

/* The rows without those that are equal to their predecessor. */
static size_t drop_repeated(const SetOrder *o, Value **rows, size_t n, bool *up) {
    size_t out = n > 0;
    *up = true;
    for (size_t i = 1; i < n; i++) {
        const int c = row_cmp(o, rows[out - 1], rows[i]);
        if (!c) continue;
        *up = *up && c < 0;
        rows[out++] = rows[i];
    }
    return out;
}

/* Equal values have often the same (1 and 1.0 have not). */
static inline uint64_t row_hash(const SetOrder *o, const Value *r) {
    uint64_t h = 0;
    for (int i = 0; i < o->ncols; i++) {
        uint64_t x = (uint64_t)r[i].u.i;
        if (r[i].type == VT_TEXT || r[i].type == VT_BLOB) {
            const uint32_t n = r[i].n, end = n < 8 ? n : 8;
            x = 0;
            memcpy(&x, r[i].u.s, end);
            if (n > 8) {
                uint64_t y;
                memcpy(&y, r[i].u.s + n - 8, 8);
                x ^= y * 31;
            }
            x += n;
        } else if (r[i].type == VT_NULL || r[i].type == VT_VECTOR) {
            x = r[i].type;
        }
        h = (h ^ x) * 0x9E3779B97F4A7C15ull;
        h ^= h >> 32;
    }
    return h;
}

/* Leaves out most of the rows that came before, by a small table of rows
 * seen: far fewer to sort where a few values come again and again. */
static size_t drop_seen(const SetOrder *o, Value **rows, size_t n) {
    enum { SLOTS = 1 << 14, TRIAL = ROWS_FROM(8192) };
    if (n < TRIAL) return n;
    Value **seen = xcalloc(SLOTS, sizeof *seen);
    size_t out = 0;
    for (size_t i = 0; i < n; i++) {
        if (i == TRIAL && out > TRIAL - TRIAL / 8) { /* (hardly any) */
            memmove(rows + out, rows + i, sizeof *rows * (n - i));
            out += n - i;
            break;
        }
        Value **s = &seen[row_hash(o, rows[i]) >> 50 & (SLOTS - 1)];
        if (*s && row_cmp(o, *s, rows[i]) == 0) continue;
        *s = rows[out++] = rows[i];
    }
    free(seen);
    return out;
}

size_t rows_to_set(const SetOrder *o, Value **rows, size_t n) {
    bool up;
    n = drop_repeated(o, rows, n, &up);
    if (up) return n;
    n = drop_seen(o, rows, n);
    rows_sort(o, rows, n);
    return drop_repeated(o, rows, n, &up);
}

size_t rows_merge(const SetOrder *o, CompoundOp op, Value *const *a, size_t na, Value *const *b, size_t nb, Value **out) {
    size_t i = 0, j = 0, n = 0;
    while (i < na && j < nb) {
        const int c = row_cmp(o, a[i], b[j]);
        if (c < 0) {
            if (op != CO_INTERSECT) out[n++] = a[i];
            i++;
        } else if (c > 0) {
            if (op == CO_UNION) out[n++] = b[j];
            j++;
        } else {
            if (op != CO_EXCEPT) out[n++] = op == CO_UNION ? b[j] : a[i];
            i++, j++;
        }
    }
    for (; i < na && op != CO_INTERSECT; i++) out[n++] = a[i];
    for (; j < nb && op == CO_UNION; j++) out[n++] = b[j];
    return n;
}
