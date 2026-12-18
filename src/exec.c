#include "exec.h"
#include "catalog.h"
#include "eval.h"
#include "parser.h"
#include "reader.h"
#include "util.h"

#include <stdlib.h>
#include <string.h>

struct Db {
    char *path;      /* NULL for an in-memory database */
    Catalog catalog;
    Arena stmt_arena;
};

Db *db_open(const char *path, char *errbuf, size_t errlen) {
    (void)errbuf;
    (void)errlen;
    Db *db = xcalloc(1, sizeof(Db));
    db->path = path ? xstrndup(path, strlen(path)) : NULL;
    catalog_init(&db->catalog);
    arena_init(&db->stmt_arena, 64 * 1024);
    return db;
}

void db_close(Db *db) {
    if (!db) return;
    catalog_free(&db->catalog);
    arena_free(&db->stmt_arena);
    free(db->path);
    free(db);
}

static bool is_rowid_name(const char *n) {
    size_t len = strlen(n);
    return ascii_casecmp_n(n, len, "rowid", 5) == 0 || ascii_casecmp_n(n, len, "oid", 3) == 0 ||
           ascii_casecmp_n(n, len, "_rowid_", 7) == 0;
}

static void column_list_hint(DbError *err, const Table *t) {
    char buf[400];
    size_t o = 0;
    for (int i = 0; i < t->ncols && i < 20 && o < sizeof buf - 64; i++) {
        o += (size_t)snprintf(buf + o, sizeof buf - o, "%s%s", i ? ", " : "", t->cols[i].name);
    }
    buf[o < sizeof buf ? o : sizeof buf - 1] = 0;
    db_error_hint(err, "columns of %s: %s", t->name, buf);
}

/* Resolves column references against table t (may be NULL). */
static bool bind_expr(Expr *e, const Table *t, DbError *err) {
    if (!e) return true;
    if (e->kind == EX_COLUMN) {
        if (!t || (e->table && ascii_casecmp_n(e->table, strlen(e->table), t->name, strlen(t->name)))) {
            if (e->table) {
                return db_error(err, "no_such_column", e->off, "no such column: %s.%s", e->table, e->name);
            }
            return db_error(err, "no_such_column", e->off, "no such column: %s", e->name);
        }
        int c = table_find_column(t, e->name);
        if (c < 0 && is_rowid_name(e->name)) {
            e->col = -1;
            e->aff = AFF_INTEGER;
            return true;
        }
        if (c < 0) {
            db_error(err, "no_such_column", e->off, "no such column: %s", e->name);
            column_list_hint(err, t);
            return false;
        }
        e->col = c;
        e->aff = t->cols[c].aff;
        return true;
    }
    if (e->kind == EX_COLUMN || e->kind == EX_LITERAL) return true;
    if (!bind_expr(e->a, t, err) || !bind_expr(e->b, t, err) || !bind_expr(e->c, t, err)) {
        return false;
    }
    for (int i = 0; i < e->nargs; i++) {
        if (!bind_expr(e->args[i], t, err)) return false;
    }
    return true;
}

static const char *result_name(const ResultCol *rc, const Table *t) {
    if (rc->alias) return rc->alias;
    if (rc->e->kind == EX_COLUMN) {
        /* the table's spelling of the name, as SQLite reports it */
        if (t && rc->e->col >= 0) return t->cols[rc->e->col].name;
        return rc->e->name;
    }
    return rc->text;
}

/* ---- buffered SELECT: DISTINCT and ORDER BY ---- */

typedef struct SortRow {
    Value *vals;
    Value *keys;
} SortRow;

typedef struct SortSpec {
    const OrderTerm *terms;
    int n;
} SortSpec;

static int compare_keys(const SortSpec *sp, const Value *a, const Value *b) {
    for (int i = 0; i < sp->n; i++) {
        const OrderTerm *ot = &sp->terms[i];
        bool an = a[i].type == VT_NULL, bn = b[i].type == VT_NULL;
        int c;
        if (an || bn) {
            if (an && bn) continue;
            bool nulls_first = ot->nulls ? ot->nulls == 1 : !ot->desc;
            c = an ? -1 : 1;
            if (!nulls_first) c = -c;
            return c;
        }
        c = value_compare(a[i], b[i]);
        if (c) return ot->desc ? -c : c;
    }
    return 0;
}

/* Stable merge sort (keeps insertion order for equal keys). */
static void merge_sort(SortRow *v, SortRow *tmp, size_t n, const SortSpec *sp) {
    if (n < 2) return;
    size_t h = n / 2;
    merge_sort(v, tmp, h, sp);
    merge_sort(v + h, tmp, n - h, sp);
    size_t i = 0, j = h, k = 0;
    while (i < h && j < n) {
        if (compare_keys(sp, v[j].keys, v[i].keys) < 0) tmp[k++] = v[j++];
        else tmp[k++] = v[i++];
    }
    while (i < h) tmp[k++] = v[i++];
    while (j < n) tmp[k++] = v[j++];
    memcpy(v, tmp, n * sizeof(SortRow));
}

/* Serializes a row so that rows equal for DISTINCT give equal bytes. */
static void distinct_key(StrBuf *sb, const Value *vals, int n) {
    sb_clear(sb);
    for (int i = 0; i < n; i++) {
        Value v = vals[i];
        if (v.type == VT_REAL && v.u.r >= -9223372036854775808.0 && v.u.r < 9223372036854775808.0 &&
            (double)(int64_t)v.u.r == v.u.r) {
            v = v_int((int64_t)v.u.r);
        }
        char tag = "nirtbv"[v.type];
        sb_putc(sb, tag);
        switch (v.type) {
        case VT_NULL: break;
        case VT_INT: sb_append(sb, (const char *)&v.u.i, 8); break;
        case VT_REAL: sb_append(sb, (const char *)&v.u.r, 8); break;
        case VT_TEXT:
        case VT_BLOB:
            sb_append(sb, (const char *)&v.n, 4);
            sb_append(sb, v.u.s, v.n);
            break;
        case VT_VECTOR:
            sb_append(sb, (const char *)&v.n, 4);
            sb_append(sb, (const char *)v.u.v, (size_t)v.n * sizeof(float));
            break;
        }
    }
}

/* ORDER BY terms that are a column number or a result alias refer to a
 * result column (index >= 0); others are evaluated on the source row. */
static bool resolve_order(const Select *s, const Table *t, const ResultCol *rcs, int ncols,
                          int *ref, DbError *err) {
    for (int i = 0; i < s->norder; i++) {
        Expr *e = s->order[i].e;
        ref[i] = -1;
        if (e->kind == EX_LITERAL && e->lit.type == VT_INT) {
            if (e->lit.u.i < 1 || e->lit.u.i > ncols) {
                return db_error(err, "syntax_error", e->off,
                                "%d%s ORDER BY term out of range - should be between 1 and %d", i + 1,
                                i == 0 ? "st" : i == 1 ? "nd" : i == 2 ? "rd" : "th", ncols);
            }
            ref[i] = (int)e->lit.u.i - 1;
            continue;
        }
        if (e->kind == EX_COLUMN && !e->table) {
            for (int c = 0; c < ncols; c++) {
                const char *al = rcs[c].alias;
                if (al && ascii_casecmp_n(al, strlen(al), e->name, strlen(e->name)) == 0) {
                    ref[i] = c;
                    break;
                }
            }
            if (ref[i] >= 0) continue;
        }
        if (!bind_expr(e, t, err)) return false;
    }
    return true;
}

static bool select_buffered(Select *s, Table *t, ResultCol *rcs, int ncols, EvalCtx *ctx,
                            int64_t limit, int64_t offset, Output *out) {
    Arena *a = ctx->arena;
    DbError *err = ctx->err;
    int *ref = arena_alloc(a, sizeof(int) * (size_t)(s->norder + 1));
    if (!resolve_order(s, t, rcs, ncols, ref, err)) return false;
    VEC(SortRow) rows = {0};
    HashMap seen;
    hm_init(&seen, false);
    StrBuf key;
    sb_init(&key);
    bool ok = true;
    size_t nsrc = t ? t->rows.len : 1;
    for (size_t r = 0; r < nsrc && ok; r++) {
        if (t) {
            ctx->row = t->rows.items[r]->vals;
            ctx->rowid = t->rows.items[r]->rowid;
        }
        if (s->where) {
            Value w;
            if (!eval_expr(ctx, s->where, &w)) {
                ok = false;
                break;
            }
            if (value_truth(w) != 1) continue;
        }
        SortRow sr;
        sr.vals = arena_alloc_raw(a, sizeof(Value) * (size_t)(ncols + 1));
        for (int i = 0; i < ncols && ok; i++) ok = eval_expr(ctx, rcs[i].e, &sr.vals[i]);
        if (!ok) break;
        if (s->distinct) {
            distinct_key(&key, sr.vals, ncols);
            if (hm_get(&seen, key.buf, key.len, NULL)) continue;
            hm_put(&seen, key.buf, key.len, NULL);
        }
        sr.keys = arena_alloc_raw(a, sizeof(Value) * (size_t)(s->norder + 1));
        for (int i = 0; i < s->norder && ok; i++) {
            if (ref[i] >= 0) sr.keys[i] = sr.vals[ref[i]];
            else ok = eval_expr(ctx, s->order[i].e, &sr.keys[i]);
        }
        if (!ok) break;
        vec_push(&rows, sr);
    }
    sb_free(&key);
    hm_free(&seen);
    if (ok) {
        if (s->norder && rows.len > 1) {
            SortSpec sp = {s->order, s->norder};
            SortRow *tmp = xmalloc(sizeof(SortRow) * rows.len);
            merge_sort(rows.items, tmp, rows.len, &sp);
            free(tmp);
        }
        int64_t produced = 0;
        for (size_t i = (size_t)offset; i < rows.len && limit != 0; i++) {
            out_row(out, rows.items[i].vals);
            if (limit > 0 && ++produced >= limit) break;
        }
        out_end_rows(out);
    }
    vec_free(&rows);
    return ok;
}

static bool eval_int(EvalCtx *ctx, Expr *e, int64_t *out) {
    Value v;
    if (!bind_expr(e, NULL, ctx->err) || !eval_expr(ctx, e, &v)) return false;
    *out = value_as_int(v);
    return true;
}

static bool exec_select(Db *db, Select *s, Output *out, DbError *err) {
    Arena *a = &db->stmt_arena;
    EvalCtx ctx = {.arena = a, .err = err};
    Table *t = NULL;
    if (s->from) {
        t = catalog_find(&db->catalog, s->from);
        if (!t) return db_error(err, "no_such_table", s->from_off, "no such table: %s", s->from);
    }
    /* expand * into one expression per column */
    VEC(ResultCol) cols = {0};
    for (int i = 0; i < s->ncols; i++) {
        ResultCol rc = s->cols[i];
        if (rc.e->kind != EX_STAR) {
            vec_push(&cols, rc);
            continue;
        }
        if (!t) {
            vec_free(&cols);
            return db_error(err, "syntax_error", rc.e->off, "no tables specified");
        }
        for (int c = 0; c < t->ncols; c++) {
            ResultCol x = {0};
            x.e = arena_alloc(a, sizeof(Expr));
            x.e->kind = EX_COLUMN;
            x.e->off = rc.e->off;
            x.e->name = t->cols[c].name;
            x.text = t->cols[c].name;
            vec_push(&cols, x);
        }
    }
    int ncols = (int)cols.len;
    ResultCol *rcs = arena_alloc(a, sizeof(ResultCol) * (cols.len + 1));
    if (cols.len) memcpy(rcs, cols.items, sizeof(ResultCol) * cols.len);
    vec_free(&cols);

    for (int i = 0; i < ncols; i++) {
        if (!bind_expr(rcs[i].e, t, err)) return false;
    }
    if (!bind_expr(s->where, t, err)) return false;
    int64_t limit = -1, offset = 0;
    if (s->limit && !eval_int(&ctx, s->limit, &limit)) return false;
    if (s->offset && !eval_int(&ctx, s->offset, &offset)) return false;
    if (offset < 0) offset = 0;

    const char **names = arena_alloc(a, sizeof(char *) * (size_t)(ncols + 1));
    Value *row = arena_alloc(a, sizeof(Value) * (size_t)(ncols + 1));
    for (int i = 0; i < ncols; i++) names[i] = result_name(&rcs[i], t);
    out_begin_rows(out, ncols, names);

    size_t nsrc = t ? t->rows.len : 1;
    if (s->norder || s->distinct) {
        return select_buffered(s, t, rcs, ncols, &ctx, limit, offset, out);
    }
    int64_t produced = 0;
    for (size_t r = 0; r < nsrc && limit != 0; r++) {
        if (t) {
            ctx.row = t->rows.items[r]->vals;
            ctx.rowid = t->rows.items[r]->rowid;
        }
        if (s->where) {
            Value w;
            if (!eval_expr(&ctx, s->where, &w)) return false;
            if (value_truth(w) != 1) continue;
        }
        if (offset > 0) {
            offset--;
            continue;
        }
        for (int i = 0; i < ncols; i++) {
            if (!eval_expr(&ctx, rcs[i].e, &row[i])) return false;
        }
        out_row(out, row);
        produced++;
        if (limit > 0 && produced >= limit) break;
    }
    out_end_rows(out);
    return true;
}

static bool exec_create_table(Db *db, CreateTable *c, Output *out, DbError *err) {
    if (catalog_find(&db->catalog, c->name)) {
        if (c->if_not_exists) {
            out_changes(out, 0);
            return true;
        }
        return db_error(err, "table_exists", c->name_off, "table %s already exists", c->name);
    }
    for (int i = 0; i < c->ncols; i++) {
        for (int j = 0; j < i; j++) {
            const char *x = c->cols[i].name, *y = c->cols[j].name;
            if (ascii_casecmp_n(x, strlen(x), y, strlen(y)) == 0) {
                return db_error(err, "syntax_error", c->name_off, "duplicate column name: %s", x);
            }
        }
    }
    Table *t = catalog_create(&db->catalog, c->name);
    for (int i = 0; i < c->ncols; i++) table_add_column(t, c->cols[i].name, c->cols[i].type);
    out_changes(out, 0);
    return true;
}

static bool exec_drop_table(Db *db, DropTable *d, Output *out, DbError *err) {
    if (!catalog_find(&db->catalog, d->name)) {
        if (d->if_exists) {
            out_changes(out, 0);
            return true;
        }
        return db_error(err, "no_such_table", d->name_off, "no such table: %s", d->name);
    }
    catalog_drop(&db->catalog, d->name);
    out_changes(out, 0);
    return true;
}

static bool exec_insert(Db *db, Stmt *st, Output *out, DbError *err) {
    Insert *ins = st->insert;
    Arena *a = &db->stmt_arena;
    Table *t = catalog_find(&db->catalog, ins->table);
    if (!t) return db_error(err, "no_such_table", ins->table_off, "no such table: %s", ins->table);
    int ntarget = ins->cols ? ins->ncols : t->ncols;
    int *target = arena_alloc(a, sizeof(int) * (size_t)(ntarget + 1));
    for (int i = 0; i < ntarget; i++) {
        if (!ins->cols) {
            target[i] = i;
            continue;
        }
        target[i] = table_find_column(t, ins->cols[i]);
        if (target[i] < 0) {
            db_error(err, "no_such_column", ins->col_offs[i], "table %s has no column named %s",
                     t->name, ins->cols[i]);
            column_list_hint(err, t);
            return false;
        }
    }
    if (ins->row_len != ntarget) {
        if (ins->cols) {
            return db_error(err, "syntax_error", st->off, "%d values for %d columns", ins->row_len,
                            ntarget);
        }
        return db_error(err, "syntax_error", st->off, "table %s has %d columns but %d values were supplied",
                        t->name, t->ncols, ins->row_len);
    }
    /* Evaluate every row first, so a failing row stores nothing. */
    EvalCtx ctx = {.arena = a, .err = err};
    Value **rows = arena_alloc(a, sizeof(Value *) * (size_t)(ins->nrows + 1));
    for (int r = 0; r < ins->nrows; r++) {
        Value *vals = arena_alloc(a, sizeof(Value) * (size_t)(t->ncols + 1));
        for (int i = 0; i < ntarget; i++) {
            Expr *e = ins->rows[r][i];
            Value v;
            if (!bind_expr(e, NULL, err) || !eval_expr(&ctx, e, &v)) return false;
            vals[target[i]] = apply_affinity(a, v, t->cols[target[i]].aff);
        }
        rows[r] = vals;
    }
    for (int r = 0; r < ins->nrows; r++) table_insert(t, rows[r]);
    out_changes(out, ins->nrows);
    return true;
}

void db_execute(Db *db, const char *text, size_t len, int line, int col, Output *out) {
    DbError err = {0};
    Stmt *st = parse_statement(&db->stmt_arena, text, len, &err);
    bool ok = false;
    if (st) {
        switch (st->kind) {
        case ST_SELECT: ok = exec_select(db, st->select, out, &err); break;
        case ST_CREATE_TABLE: ok = exec_create_table(db, st->create, out, &err); break;
        case ST_DROP_TABLE: ok = exec_drop_table(db, st->drop, out, &err); break;
        case ST_INSERT: ok = exec_insert(db, st, out, &err); break;
        }
        if (!ok && !err.set) db_error(&err, "internal_error", st->off, "statement failed");
    }
    if (err.set) {
        out_discard(out);
        int l, c;
        size_t off = err.off <= len ? err.off : len;
        text_position(text, off, line, col, &l, &c);
        out_error(out, &err, l, c);
    }
    arena_reset(&db->stmt_arena);
}
