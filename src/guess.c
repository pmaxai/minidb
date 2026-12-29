#include "guess.h"
#include "rowhold.h"
#include "select_int.h"

static bool named_already(RowSink *k, int ncols, const char *const *names) {
    (void)k, (void)ncols, (void)names;
    return true;
}

/* The subquery gives so many rows the next time (0: all). */
static void gives(Db *db, Select *s, int64_t most) {
    Select *q = s->guess;
    *q->rn_cut = false;
    if (!q->no_ties) {
        q->rn_lead = most;
    } else if (most) {
        q->limit->lit = v_int(most);
    } else {
        q->limit = NULL;
        q->norder = 0;
        q->no_ties = false;
    }
    s->from[s->guess_item].kept = NULL;
    for (size_t i = 0; i < db->ctes.len; i++) {
        if (db->ctes.items[i]->sel == q) db->ctes.items[i]->table = NULL;
    }
    if (most) return;
    s->guess = NULL;
    s->guessed = true;
}

bool guess_run(Db *db, Select *s, SourceList *sl, RowSink *sink, EvalCtx *ctx) {
    enum { MOST = 2000 };
    const Select *q = s->guess;
    const int64_t wanted = s->limit->lit.u.i;
    RowSink named = *sink; /* (the statement's columns are named once, whichever run gives the rows) */
    named.begin = named_already;
    int64_t last = 0;
    for (int64_t most = q->no_ties ? q->limit->lit.u.i : q->rn_lead; most;) {
        RowHold h;
        row_hold(&h, sink, ctx->arena, 0);
        EvalCtx own = *ctx;
        const bool ok = select_on(db, s, sl, &h.sink, &own);
        const int64_t got = (int64_t)h.rows.len;
        if (ok && (got >= wanted || !*q->rn_cut)) return row_hold_give(&h);
        row_hold_free(&h);
        if (!ok) return false;
        most = most * 2 * wanted / (got + 1) > most * 8 ? most * 2 * wanted / (got + 1) : most * 8;
        if (most > MOST || (got && got == last)) most = 0; /* (no more came of eight times as many: there may be none, as with few partitions) */
        last = got;
        gives(db, s, most);
        if (!build_sources(db, s, sl, ctx)) return false;
        sink = &named;
    }
    return select_on(db, s, sl, &named, ctx);
}
