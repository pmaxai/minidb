/* Indexes on expressions or with a WHERE: see xindex.h. */
#include "xindex.h"

#include "aggregate.h"
#include "exec_int.h"
#include "functions.h"
#include "lexer.h"
#include "parser.h"
#include "textutil.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The first thing SQLite refuses in an index expression or WHERE (what:
 * "index expressions" / "partial index WHERE clauses"), or NULL. */
static bool refuse(const Expr *e, const char *what, DbError *err) {
    if (!e) return true;
    if (e->sub) return db_error(err, "syntax_error", e->off, "subqueries prohibited in %s", what);
    if (e->kind == EX_FUNC && (e->win || aggregate_kind(e) != AGG_NONE)) {
        return db_error(err, "syntax_error", e->off, "misuse of %s function %s()", e->win ? "window" : "aggregate",
                        e->name);
    }
    if (e->kind == EX_FUNC && e->fdef && e->fdef->nondet) {
        return db_error(err, "syntax_error", e->off, "non-deterministic functions prohibited in %s", what);
    }
    if (e->kind == EX_MATCH || e->kind == EX_FTS_AUX || e->kind == EX_ROW || e->kind == EX_ROWCMP) {
        return db_error(err, "syntax_error", e->off, "this expression is not supported in %s", what);
    }
    if (!refuse(e->a, what, err) || !refuse(e->b, what, err) || !refuse(e->c, what, err)) return false;
    for (int i = 0; i < e->nargs; i++) {
        if (!refuse(e->args[i], what, err)) return false;
    }
    return true;
}

static void one_source(Table *t, SourceList *sl, Source *src) {
    memset(src, 0, sizeof *src);
    src->t = t;
    src->name = t->name;
    memset(sl, 0, sizeof *sl);
    sl->src = src;
    sl->n = 1;
    sl->width = t->ncols + 1;
}

/* d's items and WHERE bound to t's row; colls per item; cols when all
 * items are plain columns. */
static bool bind_def(const IndexDef *d, const SourceList *sl, Arena *a, XKey *k, DbError *err) {
    memset(k, 0, sizeof *k);
    k->exprs = d->exprs;
    k->n = d->nexprs;
    k->where = d->where;
    k->colls = arena_alloc(a, sizeof(int) * (size_t)(d->nexprs + 1));
    int *cols = arena_alloc(a, sizeof(int) * (size_t)(d->nexprs + 1));
    bool plain = true;
    for (int i = 0; i < d->nexprs; i++) {
        Expr *e = d->exprs[i];
        if (!bind_expr(e, sl, err) || !refuse(e, "index expressions", err)) return false;
        int c = expr_own_collation(e);
        k->colls[i] = c >= 0 ? c : COLL_BINARY;
        const Expr *x = e->kind == EX_COLLATE ? e->a : e;
        cols[i] = x->kind == EX_COLUMN && x->depth == 0 ? x->col : -1;
        plain = plain && cols[i] >= 0;
    }
    k->cols = plain ? cols : NULL;
    if (d->where && (!bind_expr(d->where, sl, err) || !refuse(d->where, "partial index WHERE clauses", err))) return false;
    return true;
}

static const IndexDef *parse_def(Arena *a, const char *sql, DbError *err) {
    Stmt *st = parse_statement(a, sql, strlen(sql), err);
    if (!st || st->kind != ST_CREATE_INDEX) {
        if (!err->set) db_error(err, "internal_error", ERR_AT_STATEMENT, "a stored index could not be read: %s", sql);
        return NULL;
    }
    return st->index;
}

static void key_reset(XKey *k) {
    if (k->built) {
        hm_free(&k->map);
        vec_free(&k->pos);
        vec_free(&k->next);
        sb_free(&k->sb);
    }
    k->built = false;
}

void xkeys_free(XKey *k, int n) {
    for (int i = 0; i < n; i++) key_reset(&k[i]);
}

bool xkey_bytes(EvalCtx *ctx, XKey *k, const Value *vals, int64_t rowid, StrBuf *out, bool *in, DbError *err) {
    (void)err;
    const Value *row = ctx->row;
    int64_t rid = ctx->rowid;
    ctx->row = (Value *)vals;
    ctx->rowid = rowid;
    *in = false;
    bool ok = true;
    if (k->where) {
        Value w;
        ok = eval_expr(ctx, k->where, &w);
        if (!ok || value_truth(w) != 1) goto done;
    }
    Value tmp[16], *kv = k->n <= 16 ? tmp : arena_alloc_raw(ctx->arena, sizeof(Value) * (size_t)k->n);
    for (int i = 0; ok && i < k->n; i++) {
        ok = eval_expr(ctx, k->exprs[i], &kv[i]);
        if (!ok || kv[i].type == VT_NULL) goto done; /* (NULLs are distinct) */
        kv[i] = value_coll_key(ctx->arena, kv[i], k->colls[i]);
    }
    if (ok) {
        distinct_key(out, kv, k->n);
        *in = true;
    }
done:
    ctx->row = (Value *)row;
    ctx->rowid = rid;
    return ok;
}

static void chain_add(XKey *k, const StrBuf *key, size_t pos) {
    void *head = NULL;
    size_t prev = hm_get(&k->map, key->buf, key->len, &head) ? (size_t)(uintptr_t)head : 0;
    vec_push(&k->pos, pos);
    vec_push(&k->next, prev);
    hm_put(&k->map, key->buf, key->len, (void *)(uintptr_t)k->pos.len);
}

/* The table rows' keys of k as a lookup kept on the table (Table.keyidx,
 * under the XIndex's seq: carried through appends and table copies as the
 * unique keys' are), caught up with the table or made again; key bytes ->
 * Row* (the rows of a unique index have distinct keys). NULL after an
 * error. */
static KeyIdx *table_keys(EvalCtx *ctx, XKey *k, Table *t, DbError *err) {
    KeyIdx *ki = NULL;
    for (int i = 0; i < t->nkeyidx && !ki; i++) {
        if (t->keyidx[i].seq == k->x->seq) ki = &t->keyidx[i];
    }
    if (!ki) {
        t->keyidx = xrealloc(t->keyidx, sizeof(KeyIdx) * (size_t)(t->nkeyidx + 1));
        ki = &t->keyidx[t->nkeyidx++];
        memset(ki, 0, sizeof *ki);
        hm_init(&ki->map, false);
        ki->seq = k->x->seq;
        ki->version = UINT64_MAX; /* (not valid yet) */
    }
    if (ki->version != t->version || ki->nrows > t->rows.len) {
        hm_free(&ki->map);
        hm_init(&ki->map, false);
        ki->nrows = 0;
        ki->version = t->version;
    }
    StrBuf sb;
    sb_init(&sb);
    bool ok = true;
    for (size_t r = ki->nrows; ok && r < t->rows.len; r++) {
        Row *row = t->rows.items[r];
        bool in;
        ok = xkey_bytes(ctx, k, row->vals, row->rowid, &sb, &in, err);
        if (ok && in) hm_put(&ki->map, sb.buf, sb.len, row);
    }
    sb_free(&sb);
    if (!ok) {
        ki->version = UINT64_MAX;
        return NULL;
    }
    ki->nrows = t->rows.len;
    return ki;
}

/* The position of row in t (rows in rowid order: a binary search). */
static long row_position(const Table *t, const Row *row) {
    if (!t->unsorted) {
        size_t lo = 0, hi = t->rows.len;
        while (lo < hi) {
            size_t mid = lo + (hi - lo) / 2;
            if (t->rows.items[mid]->rowid < row->rowid) lo = mid + 1;
            else hi = mid;
        }
        if (lo < t->rows.len && t->rows.items[lo] == row) return (long)lo;
    }
    for (size_t r = 0; r < t->rows.len; r++) {
        if (t->rows.items[r] == row) return (long)r;
    }
    return -1;
}

bool xkey_clash(EvalCtx *ctx, XKey *k, Table *t, const Value *vals, int64_t rowid, const bool *gone,
                const bool *skip, long *r, long *j, bool *found, DbError *err) {
    *found = false;
    *r = *j = -1;
    if (!k->built) { /* the statement's new rows (positions j) */
        hm_init(&k->map, false);
        sb_init(&k->sb);
        k->built = true;
        k->nrows = 0;
    }
    KeyIdx *ki = table_keys(ctx, k, t, err);
    if (!ki) return false;
    bool in;
    if (!xkey_bytes(ctx, k, vals, rowid, &k->sb, &in, err)) return false;
    if (!in) return true;
    void *hit = NULL;
    if (hm_get(&ki->map, k->sb.buf, k->sb.len, &hit)) {
        long p = row_position(t, hit);
        if (p >= 0 && !(gone && gone[p])) {
            *r = p;
            *found = true;
            return true;
        }
    }
    void *head = NULL;
    if (!hm_get(&k->map, k->sb.buf, k->sb.len, &head)) return true;
    size_t best_j = SIZE_MAX;
    for (size_t e = (size_t)(uintptr_t)head; e; e = k->next.items[e - 1]) {
        size_t p = k->pos.items[e - 1];
        if (!(skip && skip[p]) && p < best_j) best_j = p;
    }
    if (best_j == SIZE_MAX) return true;
    *j = (long)best_j;
    *found = true;
    return true;
}

void xkey_add(EvalCtx *ctx, XKey *k, const Value *vals, int64_t rowid, size_t j) {
    if (!k->built) return; /* (made at its first clash test, which every new row has) */
    bool in;
    DbError scratch = {0};
    if (xkey_bytes(ctx, k, vals, rowid, &k->sb, &in, &scratch) && in) chain_add(k, &k->sb, j);
}

bool xkey_error(const Table *t, const XKey *k, const Value *vals, uint32_t off, DbError *err) {
    if (!k->cols) {
        db_error(err, "unique_violation", off, "UNIQUE constraint failed: index '%s'", k->x->name);
        db_error_hint(err, "table %s already has a row with the same values of the index %s: %s", t->name,
                      k->x->name, k->x->sql);
        return false;
    }
    StrBuf cols = {0}, shown = {0};
    for (int i = 0; i < k->n; i++) {
        sb_printf(&cols, "%s%s.%s", i ? ", " : "", t->name, t->cols[k->cols[i]].name);
        if (i) sb_puts(&shown, ", ");
        value_to_json(&shown, vals[k->cols[i]]);
    }
    db_error(err, "unique_violation", off, "UNIQUE constraint failed: %s", sb_cstr(&cols));
    db_error_hint(err, "table %s already has a row with %s = %s%s%s", t->name, sb_cstr(&cols), sb_cstr(&shown),
                  k->x->partial ? " in the partial index " : "", k->x->partial ? k->x->name : "");
    sb_free(&cols);
    sb_free(&shown);
    return false;
}

bool xkeys_prepare(Db *db, Table *t, const SourceList *sl, XKey **out, int *n, DbError *err) {
    *out = NULL;
    *n = 0;
    int m = 0;
    for (size_t i = 0; i < t->xindexes.len; i++) m += t->xindexes.items[i].unique;
    if (!m) return true;
    Arena *a = &db->stmt_arena;
    XKey *k = arena_alloc(a, sizeof(XKey) * (size_t)m);
    for (size_t i = 0; i < t->xindexes.len; i++) {
        const XIndex *x = &t->xindexes.items[i];
        if (!x->unique) continue;
        const IndexDef *d = parse_def(a, x->sql, err);
        if (!d || !bind_def(d, sl, a, &k[*n], err)) return false;
        k[*n].x = x;
        (*n)++;
    }
    *out = k;
    return true;
}

bool xindex_create(Db *db, Table *t, const IndexDef *d, DbError *err) {
    Arena *a = &db->stmt_arena;
    SourceList sl;
    Source src;
    one_source(t, &sl, &src);
    XKey k;
    if (!bind_def(d, &sl, a, &k, err)) return false;
    XIndex x = {.name = xstrndup(d->name, strlen(d->name)), .sql = xstrndup(d->sql, strlen(d->sql)), .unique = d->unique,
                .partial = d->where != NULL, .seq = 0};
    k.x = &x;
    bool ok = true;
    if (d->unique) { /* the rows must hold already */
        EvalCtx ctx;
        eval_ctx_for(&ctx, db, &sl, err);
        hm_init(&k.map, false);
        sb_init(&k.sb);
        k.built = true;
        for (size_t r = 0; ok && r < t->rows.len; r++) {
            const Row *row = t->rows.items[r];
            bool in;
            ok = xkey_bytes(&ctx, &k, row->vals, row->rowid, &k.sb, &in, err);
            if (!ok || !in) continue;
            if (hm_get(&k.map, k.sb.buf, k.sb.len, NULL)) ok = xkey_error(t, &k, row->vals, d->name_off, err);
            else hm_put(&k.map, k.sb.buf, k.sb.len, NULL);
        }
        key_reset(&k);
    }
    if (!ok) {
        free(x.name);
        free(x.sql);
        return false;
    }
    x.seq = catalog_next_seq();
    vec_push(&t->xindexes, x);
    return true;
}

/* ---- reading and rewriting the stored text ---- */

static bool reads_name(const Expr *e, const char *name) {
    if (!e) return false;
    if (e->kind == EX_COLUMN && !e->table && ascii_casecmp_n(e->name, strlen(e->name), name, strlen(name)) == 0) return true;
    if (reads_name(e->a, name) || reads_name(e->b, name) || reads_name(e->c, name)) return true;
    for (int i = 0; i < e->nargs; i++) {
        if (reads_name(e->args[i], name)) return true;
    }
    return false;
}

bool xindex_reads(Db *db, const Table *t, const XIndex *x, const char *name) {
    (void)t;
    DbError scratch = {0};
    const IndexDef *d = parse_def(&db->stmt_arena, x->sql, &scratch);
    if (!d) return false;
    for (int i = 0; i < d->nexprs; i++) {
        if (reads_name(d->exprs[i], name)) return true;
    }
    return reads_name(d->where, name);
}

static void put_ident(StrBuf *sb, const char *s, bool quote) {
    bool plain = !quote && lexer_name_start(s[0]);
    for (const char *p = s; *p && plain; p++) plain = lexer_name_char(*p);
    if (plain) {
        sb_puts(sb, s);
        return;
    }
    sb_putc(sb, '"');
    for (const char *p = s; *p; p++) {
        if (*p == '"') sb_putc(sb, '"');
        sb_putc(sb, *p);
    }
    sb_putc(sb, '"');
}

/* The name a token spells (quotes removed) equals name. */
static bool tok_names(const Token *t, const char *name) {
    size_t n = strlen(name);
    if (t->kind == TK_IDENT) return t->n == n && ascii_casecmp_n(t->p, t->n, name, n) == 0;
    if (t->kind != TK_QIDENT || t->n < 2) return false;
    char q = t->p[0] == '[' ? ']' : t->p[0];
    char buf[256];
    size_t o = 0;
    for (size_t i = 1; i + 1 < t->n && o < sizeof buf - 1; i++) {
        buf[o++] = t->p[i];
        if (t->p[i] == q && q != ']' && i + 2 < t->n && t->p[i + 1] == q) i++;
    }
    return o == n && ascii_casecmp_n(buf, o, name, n) == 0;
}

/* Rewrites x->sql: the table name after ON (table = true), or column
 * names inside the parentheses and the WHERE (not function or
 * collation names). */
static char *rewrite(const XIndex *x, bool table, const char *old, const char *new_name) {
    const char *s = x->sql;
    size_t len = strlen(s), copied = 0;
    StrBuf out;
    sb_init(&out);
    Lexer lx;
    lexer_init(&lx, s, len);
    int state = 0; /* 0 before ON, 1 the table name, 2 after it */
    Token prev = {0};
    for (Token t = lexer_next(&lx); t.kind != TK_EOF && t.kind != TK_ERROR; prev = t, t = lexer_next(&lx)) {
        bool hit = false;
        if (state == 0) {
            if (tok_is_kw(&t, "ON")) state = 1;
        } else if (state == 1) {
            hit = table;
            state = 2;
        } else if (!table && (t.kind == TK_IDENT || t.kind == TK_QIDENT) && tok_names(&t, old) &&
                   !tok_is_kw(&prev, "COLLATE")) {
            size_t save = lx.pos;
            Token nx = lexer_next(&lx);
            lx.pos = save;
            hit = !(t.kind == TK_IDENT && nx.kind == TK_OP && nx.n == 1 && nx.p[0] == '('); /* (not a function) */
        }
        if (!hit) continue;
        sb_append(&out, s + copied, t.off - copied);
        put_ident(&out, new_name, table || t.kind == TK_QIDENT);
        copied = t.off + t.n;
    }
    sb_append(&out, s + copied, len - copied);
    char *r = xstrndup(out.buf ? out.buf : "", out.len);
    sb_free(&out);
    return r;
}

char *xindex_rename_column(const XIndex *x, const char *old, const char *new_name) {
    return rewrite(x, false, old, new_name);
}

char *xindex_rename_table(const XIndex *x, const char *new_name) { return rewrite(x, true, NULL, new_name); }

bool xindex_items(Db *db, Table *t, const XIndex *x, int *n, int **cids, int **colls, bool **desc, DbError *err) {
    Arena *a = &db->stmt_arena;
    const IndexDef *d = parse_def(a, x->sql, err);
    if (!d) return false;
    SourceList sl;
    Source src;
    one_source(t, &sl, &src);
    XKey k;
    if (!bind_def(d, &sl, a, &k, err)) return false;
    *n = d->nexprs;
    *cids = arena_alloc(a, sizeof(int) * (size_t)(d->nexprs + 1));
    for (int i = 0; i < d->nexprs; i++) {
        const Expr *e = d->exprs[i], *c = e->kind == EX_COLLATE ? e->a : e;
        (*cids)[i] = c->kind == EX_COLUMN && c->depth == 0 && c->col >= 0 ? c->col : -2;
    }
    *colls = k.colls;
    *desc = d->desc;
    return true;
}

static KeyIdx *kept_keys(Table *t, const XKey *k, uint64_t v) {
    for (int i = 0; i < t->nkeyidx; i++) {
        KeyIdx *ki = &t->keyidx[i];
        if (ki->seq == k->x->seq) return ki->version == v && ki->nrows == t->rows.len ? ki : NULL;
    }
    return NULL;
}

void xkeys_rows_out(EvalCtx *ctx, XKey *k, int n, Table *t, uint64_t v, Row *const *old, Row *const *fresh, size_t m) {
    StrBuf sb;
    sb_init(&sb);
    DbError scratch = {0};
    for (int x = 0; x < n; x++) {
        KeyIdx *ki = kept_keys(t, &k[x], v);
        bool ok = true, in;
        for (size_t j = 0; ki && ok && j < m; j++) { /* (all old keys out first: a row may take another's) */
            void *hit = NULL;
            if (!fresh[j]) continue;
            ok = xkey_bytes(ctx, &k[x], old[j]->vals, old[j]->rowid, &sb, &in, &scratch);
            if (ok && in && hm_get(&ki->map, sb.buf, sb.len, &hit) && hit == old[j]) hm_remove(&ki->map, sb.buf, sb.len, NULL);
        }
        if (ki && !ok) ki->version = UINT64_MAX;
    }
    sb_free(&sb);
}

void xkeys_rows_in(EvalCtx *ctx, XKey *k, int n, Table *t, uint64_t v, Row *const *fresh, size_t m) {
    StrBuf sb;
    sb_init(&sb);
    DbError scratch = {0};
    for (int x = 0; x < n; x++) {
        KeyIdx *ki = kept_keys(t, &k[x], v);
        bool ok = true, in;
        for (size_t j = 0; ki && ok && j < m; j++) {
            if (!fresh[j]) continue;
            ok = xkey_bytes(ctx, &k[x], fresh[j]->vals, fresh[j]->rowid, &sb, &in, &scratch);
            if (ok && in) hm_put(&ki->map, sb.buf, sb.len, fresh[j]);
        }
        if (ki) ki->version = ok ? t->version : UINT64_MAX;
    }
    sb_free(&sb);
}
