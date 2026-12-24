/* PRAGMA integrity_check, what the rows of a table have to fulfil: NOT
 * NULL and unique keys. (The file itself: store_check.c.) */
#include "exec_int.h"
#include "labels.h"
#include "ixpick_int.h"
#include "keymap.h"
#include "pragma.h"

#include <string.h>

/* The values of index ix for row r, texts as its collations compare them;
 * false: the row is not in it, or equal to none (a NULL). */
static bool key_of(EvalCtx *ctx, const Index *ix, const Row *r, Value *v) {
    if (ix->k) {
        for (int i = 0; i < ix->n; i++) {
            v[i] = r->vals[ix->k->cols[i]];
            if (v[i].type == VT_NULL) return false;
        }
        return true;
    }
    ctx->row = r->vals;
    ctx->rowid = r->rowid;
    Value w;
    if (ix->xp->where && (!eval_expr(ctx, ix->xp->where, &w) || value_truth(w) != 1)) return false;
    for (int i = 0; i < ix->n; i++) {
        if (!eval_expr(ctx, ix->xp->e[i], &v[i]) || v[i].type == VT_NULL) return false;
        v[i] = value_coll_key(ctx->arena, v[i], ix->xp->coll[i]);
    }
    return true;
}

static bool any_coll(const Table *t, const TableKey *k) {
    for (int i = 0; i < k->n; i++) {
        if (key_coll(t, k, i)) return true;
    }
    return false;
}

void integrity_of_rows(Db *db, Table *t, StrBuf *out) {
    Arena a;
    arena_init(&a, 64 * 1024);
    for (int c = 0; c < t->ncols; c++) {
        size_t nulls = 0;
        for (size_t i = 0; i < t->rows.len && t->cols[c].not_null && c != t->ipk; i++) nulls += t->rows.items[i]->vals[c].type == VT_NULL;
        if (nulls) sb_printf(out, "NULL value in %s.%s\n", t->name, t->cols[c].name);
    }
    if (t->norowid && !labels_ok(t)) sb_printf(out, "rows of %s are not in the order of its PRIMARY KEY\n", t->name);
    int nxp;
    const XPath *xp = xpaths_of(db, t, &nxp);
    Index ix;
    for (size_t n = 0; ix_at(t, xp, nxp, n, &ix); n++) {
        if (!ix.unique || (ix.k && any_coll(t, ix.k))) continue; /* (that one is among xp, too) */
        EvalCtx ctx;
        DbError err = {0};
        eval_ctx_for(&ctx, db, NULL, &err);
        eval_borrow(&ctx, &a);
        KeyMap m;
        keymap_init(&m);
        Value *v = xcalloc((size_t)ix.n + 1, sizeof *v);
        bool fresh = true;
        for (size_t i = 0; i < t->rows.len && fresh; i++) {
            if (key_of(&ctx, &ix, t->rows.items[i], v)) keymap_add(&m, v, ix.n, &fresh);
            arena_reset(&a);
        }
        if (!fresh) {
            char name[256];
            ix_name(t, &ix, name, sizeof name);
            const char *bare = strncmp(name, "INDEX ", 6) == 0 ? name + 6 : name;
            sb_printf(out, "non-unique entry in index %s\n", bare);
        }
        free(v);
        keymap_free(&m);
    }
    arena_free(&a);
}
