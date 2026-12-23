/* The rows changed lately: see rownotes.h. */
#include "rownotes.h"

#include <stdlib.h>
#include <string.h>

#include "catalog.h"

/* Since which version t's rows were only appended to. */
static uint64_t grown_from(const Table *t) {
    return t->grow_at == t->version && t->grow_len == t->rows.len ? t->grow_from : t->version;
}

static void begin(Table *t) {
    RowNotes *w = t->notes;
    if (!w) w = t->notes = xmalloc(sizeof *w);
    w->from = grown_from(t);
    w->at = t->version;
    w->len = t->rows.len;
    w->n = 0;
    w->span[0].from = w->from;
    w->span[0].to = UINT64_MAX;
    w->nspan = 1;
}

void notes_row(Table *t, int64_t rowid) {
    RowNotes *w = t->notes;
    if (!w || w->at != t->version) {
        if (t->rows.len < NOTES_MIN_ROWS) return;
        begin(t);
        w = t->notes;
    }
    if (w->n == NOTES_MOST) { /* the older half goes */
        const int half = NOTES_MOST / 2;
        w->from = w->row[half - 1].version + 1;
        memmove(w->row, w->row + half, sizeof w->row[0] * (NOTES_MOST - half));
        w->n -= half;
    }
    w->row[w->n].version = t->version;
    w->row[w->n++].rowid = rowid;
}

void notes_follow(Table *t, uint64_t was, size_t added, bool noted) {
    RowNotes *w = t->notes;
    if (w->at != was || (!noted && t->rows.len != w->len + added)) return;
    w->at = t->version;
    w->len = t->rows.len;
}

void notes_clone(Table *c, const Table *t) {
    if (t->rows.len < NOTES_MIN_ROWS) return;
    const RowNotes *w = t->notes;
    const bool known = w && w->at == t->version && w->len == t->rows.len;
    begin(c);
    RowNotes *o = c->notes;
    o->span[0].from = known ? 0 : grown_from(t);
    if (known) {
        const int skip = w->nspan == NOTES_TABLES;
        o->from = skip && w->from < w->span[1].from ? w->span[1].from : w->from;
        o->nspan = w->nspan - skip;
        memcpy(o->span, w->span + skip, sizeof w->span[0] * (size_t)o->nspan);
        o->n = w->n;
        memcpy(o->row, w->row, sizeof w->row[0] * (size_t)w->n);
    } else {
        o->from = o->span[0].from;
    }
    o->span[o->nspan - 1].to = t->version;
    o->span[o->nspan].from = c->version;
    o->span[o->nspan++].to = UINT64_MAX;
}

static int by_rowid(const void *a, const void *b) {
    const int64_t x = *(const int64_t *)a, y = *(const int64_t *)b;
    return (x > y) - (x < y);
}

bool notes_know(const Table *t, uint64_t v) {
    const RowNotes *w = t->notes;
    if (!w || t->unsorted || w->at != t->version || w->len != t->rows.len || v < w->from || v > t->version) return false;
    int s = w->nspan - 1;
    while (s >= 0 && v < w->span[s].from) s--;
    return s >= 0 && v <= w->span[s].to;
}

bool notes_since(const Table *t, uint64_t v, int64_t *out, size_t *n) {
    if (!notes_know(t, v)) return false;
    const RowNotes *w = t->notes;
    size_t m = 0;
    for (int i = w->n; i-- > 0 && w->row[i].version >= v;) out[m++] = w->row[i].rowid;
    if (m > 1) qsort(out, m, sizeof *out, by_rowid);
    size_t o = 0;
    for (size_t i = 0; i < m; i++) {
        if (!o || out[o - 1] != out[i]) out[o++] = out[i];
    }
    *n = o;
    return true;
}
