/* See rowidset.h. */
#include "rowidset.h"

#include "inset.h"

static size_t rowid_place(const RowidSet *s, int64_t id) {
    size_t i = (size_t)mix64((uint64_t)id) & (s->cap - 1);
    while (s->used[i] && s->id[i] != id) i = (i + 1) & (s->cap - 1);
    return i;
}

void rowid_add(RowidSet *s, Arena *a, int64_t id) {
    if (s->n * 2 >= s->cap) {
        const RowidSet was = *s;
        s->cap = was.cap ? was.cap * 2 : 64;
        s->id = arena_alloc_raw(a, sizeof *s->id * s->cap);
        s->used = arena_alloc(a, sizeof *s->used * s->cap);
        for (size_t i = 0; i < was.cap; i++) {
            if (!was.used[i]) continue;
            const size_t at = rowid_place(s, was.id[i]);
            s->id[at] = was.id[i];
            s->used[at] = true;
        }
    }
    const size_t at = rowid_place(s, id);
    s->n += !s->used[at];
    s->id[at] = id;
    s->used[at] = true;
}

bool rowid_has(const RowidSet *s, int64_t id) { return s->cap && s->used[rowid_place(s, id)]; }
