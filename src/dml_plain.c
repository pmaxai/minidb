/* UPDATEs of many rows that change nothing but values no key, foreign key,
 * generated column or trigger is concerned with: each row's new version is
 * made in one go, before the next one (dml_change.c update_rows goes over
 * all of them several times, for what those need). The new rows are the
 * statement's until all are made; then the table takes them over. */
#include <stdlib.h>
#include <string.h>

#include "colindex.h"
#include "dml.h"
#include "fkey.h"
#include "keyidx.h"
#include "rownotes.h"
#include "rowmem.h"
#include "rows.h"

enum { MANY_ROWS = ROWS_FROM(512), AHEAD = 6 };

bool update_is_plain(Db *db, const Update *u, const Table *t, const int *target, size_t n) {
    if (n < MANY_ROWS || u->from || u->at || u->conflict != OC_NONE || t->conflicts || t->norowid || t->origin || t->stream || t->fts || db->ret ||
        t->xindexes.len || (t->fkeys.len && fk_on(db)) || fk_noting(db)) {
        return false;
    }
    for (int c = 0; c < t->ncols; c++) {
        if (t->cols[c].gen_sql || t->cols[c].vec_dims > 0) return false;
    }
    for (size_t k = 0; k < t->keys.len; k++) {
        const TableKey *key = &t->keys.items[k];
        for (int j = 0; j < key->n; j++) {
            for (int i = 0; i < u->n; i++) {
                if (key->cols[j] < 0 || key->cols[j] == target[i]) return false;
            }
        }
    }
    for (int i = 0; i < u->n; i++) {
        if (target[i] == t->ncols || target[i] == t->ipk || embed_calls_in(u->exprs[i])) return false;
    }
    return true;
}

bool update_plain(Db *db, const Update *u, Table *t, SourceList *sl, EvalCtx *ctx, const int *target, const size_t *order, size_t n, uint32_t off, DbError *err) {
    Arena *a = &db->stmt_arena;
    Cons cs;
    if (!cons_prepare(db, t, sl, &cs, err)) return false;
    const uint64_t v_start = t->version;
    bool *changed = arena_alloc(a, (size_t)t->ncols + 1);
    for (int i = 0; i < u->n; i++) changed[target[i]] = true;
    Value *vals = arena_alloc(a, sizeof *vals * (size_t)(t->ncols + 1));
    Row **fresh = xmalloc(sizeof *fresh * n);
    RowBulk bulk = {0};
    size_t made = 0;
    bool ok = true;
    for (; made < n && ok; made += ok) {
        const Row *row = t->rows.items[order[made]];
        if (made + AHEAD < n) {
            const char *next = (const char *)t->rows.items[order[made + AHEAD]];
            __builtin_prefetch(next);
            __builtin_prefetch(next + 64);
            __builtin_prefetch(next + 128);
        }
        ctx->row = row->vals;
        ctx->rowid = row->rowid;
        memcpy(vals, row->vals, sizeof *vals * (size_t)t->ncols);
        for (int i = 0; i < u->n && ok; i++) {
            Value v;
            ok = eval_expr(ctx, u->exprs[i], &v) && convert_for_column(a, t, target[i], v, &vals[target[i]], err, u->exprs[i]->off);
        }
        ok = ok && cons_row_checks(&cs, vals, row->rowid, OC_NONE, off, err) == 1;
        if (!ok) break;
        fresh[made] = row_new_bulk(&bulk, t, vals, row->rowid);
    }
    row_bulk_end(&bulk);
    ctx->row = NULL;
    for (int i = 0; i < u->n && ok; i++) ok = check_unrun(ctx, u->exprs[i]);
    if (!ok) {
        for (size_t j = 0; j < made; j++) row_unref(fresh[j]);
        free(fresh);
        return false;
    }
    rows_own(t);
    if (t->nkeyidx) {
        Row **olds = xmalloc(sizeof *olds * n);
        for (size_t j = 0; j < n; j++) olds[j] = t->rows.items[order[j]];
        keys_out(t, v_start, order, olds, fresh, n);
        free(olds);
    }
    for (size_t j = 0; j < n; j++) {
        Row *row = t->rows.items[order[j]];
        if (j + AHEAD < n) __builtin_prefetch(t->rows.items[order[j + AHEAD]], 1);
        table_log(t, row->rowid);
        rows_gone(t, row);
        rows_put(t, fresh[j]);
        rows_set(t, order[j], fresh[j]);
    }
    table_touch_ordered(t);
    colidx_changed(t, v_start, changed, order, fresh, n);
    keys_in(t, v_start, order, fresh, n);
    db->stored_rowid = fresh[n - 1]->rowid;
    free(fresh);
    return true;
}
