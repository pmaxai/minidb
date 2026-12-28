#include "rowhold.h"

static bool held_begin(RowSink *k, int ncols, const char *const *names) {
    RowHold *h = k->ud;
    h->ncols = ncols;
    h->to->aff = k->aff;
    h->to->colls = k->colls;
    h->to->decl = k->decl;
    h->to->types = k->types;
    return h->to->begin(h->to, ncols, names);
}

static bool held_row(RowSink *k, const Value *vals) {
    RowHold *h = k->ud;
    Value *own = arena_alloc_raw(h->a, sizeof *own * (size_t)(h->ncols + 1));
    for (int i = 0; i < h->ncols; i++) own[i] = value_copy(h->a, vals[i]);
    vec_push(&h->rows, own);
    return true;
}

void row_hold(RowHold *h, RowSink *to, Arena *a, int ncols) {
    *h = (RowHold){.sink = *to, .to = to, .a = a, .ncols = ncols};
    h->sink.begin = held_begin;
    h->sink.row = held_row;
    h->sink.room = NULL;
    h->sink.ud = h;
}

bool row_hold_give(RowHold *h) {
    bool ok = true;
    for (size_t i = 0; ok && i < h->rows.len; i++) ok = h->to->row(h->to, h->rows.items[i]);
    row_hold_free(h);
    return ok;
}

void row_hold_free(RowHold *h) { vec_free(&h->rows); }
