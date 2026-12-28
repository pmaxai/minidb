#include "guess.h"
#include "select_int.h"

#include <string.h>

typedef struct Held {
    RowSink *to;
    Arena *a;
    VEC(const Value *) rows;
    int ncols;
} Held;

/* (the statement's columns are named once, whichever run gives the rows) */
static bool held_begin(RowSink *k, int ncols, const char *const *names) {
    Held *h = k->ud;
    h->ncols = ncols;
    h->to->aff = k->aff;
    h->to->colls = k->colls;
    h->to->decl = k->decl;
    h->to->types = k->types;
    return h->to->begin(h->to, ncols, names);
}

static bool held_row(RowSink *k, const Value *vals) {
    Held *h = k->ud;
    Value *own = arena_alloc_raw(h->a, sizeof *own * (size_t)(h->ncols + 1));
    for (int i = 0; i < h->ncols; i++) own[i] = value_copy(h->a, vals[i]);
    vec_push(&h->rows, own);
    return true;
}

static bool named_already(RowSink *k, int ncols, const char *const *names) {
    (void)k, (void)ncols, (void)names;
    return true;
}

bool guess_run(Db *db, Select *s, SourceList *sl, RowSink *sink, EvalCtx *ctx) {
    Held h = {.to = sink, .a = ctx->arena};
    RowSink first = *sink;
    first.begin = held_begin;
    first.row = held_row;
    first.room = NULL;
    first.ud = &h;
    EvalCtx own = *ctx;
    bool ok = select_on(db, s, sl, &first, &own);
    if (ok && ((int64_t)h.rows.len >= s->limit->lit.u.i || !*s->guess->rn_cut)) {
        for (size_t i = 0; ok && i < h.rows.len; i++) ok = sink->row(sink, h.rows.items[i]);
        vec_free(&h.rows);
        return ok;
    }
    vec_free(&h.rows);
    if (!ok) return false;
    Select *q = s->guess;
    s->guess = NULL;
    s->guessed = true;
    q->rn_lead = 0;
    s->from[s->guess_item].kept = NULL;
    for (size_t i = 0; i < db->ctes.len; i++) {
        if (db->ctes.items[i]->sel == q) db->ctes.items[i]->table = NULL;
    }
    RowSink all = *sink;
    all.begin = named_already;
    all.row = sink->row;
    return build_sources(db, s, sl, ctx) && select_on(db, s, sl, &all, ctx);
}
