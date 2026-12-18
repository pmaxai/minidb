#include "exec.h"
#include "aggregate.h"
#include "catalog.h"
#include "eval.h"
#include "parser.h"
#include "reader.h"
#include "util.h"
#include "vector.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* A vector index. Only the "flat" method exists so far: it keeps no data
 * and searches stay exact scans. */
typedef struct VecIndex {
    char *name;
    char *table;
    int col;
    bool l2;            /* metric: l2 (true) or cosine (false) */
    const char *method; /* static name from vector_index_methods */
} VecIndex;

typedef struct MethodInfo {
    const char *area;
    const char *name;
    const char *note;
} MethodInfo;

static const MethodInfo methods[] = {
    {"vector_index", "flat", "exact scan of every vector; 100% recall, best for small tables"},
    {"distance", "scalar_f64", "reference loop in 64-bit floats"},
};

static const char *default_method(const char *area) {
    char env[64];
    snprintf(env, sizeof env, "MINIDB_%s", area);
    for (char *c = env; *c; c++) *c = (char)(*c >= 'a' && *c <= 'z' ? *c - 32 : *c);
    const char *v = getenv(env);
    if (v && *v) return v;
    for (size_t i = 0; i < sizeof methods / sizeof *methods; i++) {
        if (strcmp(methods[i].area, area) == 0) return methods[i].name;
    }
    return "";
}

struct Db {
    char *path;      /* NULL for an in-memory database */
    Catalog catalog;
    HashMap vindexes; /* name (case-insensitive) → VecIndex* */
    Arena stmt_arena;
};

Db *db_open(const char *path, char *errbuf, size_t errlen) {
    (void)errbuf;
    (void)errlen;
    Db *db = xcalloc(1, sizeof(Db));
    db->path = path ? xstrndup(path, strlen(path)) : NULL;
    catalog_init(&db->catalog);
    hm_init(&db->vindexes, true);
    arena_init(&db->stmt_arena, 64 * 1024);
    return db;
}

void db_close(Db *db) {
    if (!db) return;
    size_t it = 0;
    const HmEntry *he;
    while (hm_next(&db->vindexes, &it, &he)) {
        VecIndex *vi = he->value;
        free(vi->name);
        free(vi->table);
        free(vi);
    }
    hm_free(&db->vindexes);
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

typedef struct BindScope {
    const Table *t;
    const ResultCol *aliases;  /* result columns whose aliases may be used */
    int nalias;
} BindScope;

/* A name that is not a column may name a result column alias (SQLite
 * allows this in WHERE, GROUP BY and HAVING): the node becomes a copy of
 * the aliased, already bound expression. */
static bool bind_alias(Expr *e, const BindScope *sc) {
    if (e->table) return false;
    for (int i = 0; i < sc->nalias; i++) {
        const char *al = sc->aliases[i].alias;
        if (al && ascii_casecmp_n(al, strlen(al), e->name, strlen(e->name)) == 0) {
            *e = *sc->aliases[i].e;
            return true;
        }
    }
    return false;
}

static bool bind_scoped(Expr *e, const BindScope *sc, DbError *err);

/* Resolves column references against table t (may be NULL). */
static bool bind_expr(Expr *e, const Table *t, DbError *err) {
    BindScope sc = {t, NULL, 0};
    return bind_scoped(e, &sc, err);
}

static bool bind_scoped(Expr *e, const BindScope *sc, DbError *err) {
    const Table *t = sc->t;
    if (!e) return true;
    if (e->kind == EX_COLUMN) {
        if (!t || (e->table && ascii_casecmp_n(e->table, strlen(e->table), t->name, strlen(t->name)))) {
            if (bind_alias(e, sc)) return true;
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
        if (c < 0 && bind_alias(e, sc)) return true;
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
    if (!bind_scoped(e->a, sc, err) || !bind_scoped(e->b, sc, err) || !bind_scoped(e->c, sc, err)) {
        return false;
    }
    for (int i = 0; i < e->nargs; i++) {
        if (!bind_scoped(e->args[i], sc, err)) return false;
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

/* Collects result rows for DISTINCT / ORDER BY / grouped queries, then
 * sorts and prints them. */
typedef struct Collector {
    Select *s;
    ResultCol *rcs;
    int ncols;
    int *ref;
    EvalCtx *ctx;
    VEC(SortRow) rows;
    HashMap seen;
    StrBuf key;
} Collector;

static void collector_init(Collector *c, Select *s, ResultCol *rcs, int ncols, int *ref, EvalCtx *ctx) {
    memset(c, 0, sizeof *c);
    c->s = s;
    c->rcs = rcs;
    c->ncols = ncols;
    c->ref = ref;
    c->ctx = ctx;
    hm_init(&c->seen, false);
    sb_init(&c->key);
}

static void collector_free(Collector *c) {
    vec_free(&c->rows);
    hm_free(&c->seen);
    sb_free(&c->key);
}

/* Evaluates the result columns and sort keys for the current row. */
static bool collect_row(Collector *c) {
    Arena *a = c->ctx->arena;
    SortRow sr;
    sr.vals = arena_alloc_raw(a, sizeof(Value) * (size_t)(c->ncols + 1));
    for (int i = 0; i < c->ncols; i++) {
        if (!eval_expr(c->ctx, c->rcs[i].e, &sr.vals[i])) return false;
    }
    if (c->s->distinct) {
        distinct_key(&c->key, sr.vals, c->ncols);
        if (hm_get(&c->seen, c->key.buf, c->key.len, NULL)) return true;
        hm_put(&c->seen, c->key.buf, c->key.len, NULL);
    }
    sr.keys = arena_alloc_raw(a, sizeof(Value) * (size_t)(c->s->norder + 1));
    for (int i = 0; i < c->s->norder; i++) {
        if (c->ref[i] >= 0) sr.keys[i] = sr.vals[c->ref[i]];
        else if (!eval_expr(c->ctx, c->s->order[i].e, &sr.keys[i])) return false;
    }
    vec_push(&c->rows, sr);
    return true;
}

static void collector_finish(Collector *c, int64_t limit, int64_t offset, Output *out) {
    if (c->s->norder && c->rows.len > 1) {
        SortSpec sp = {c->s->order, c->s->norder};
        SortRow *tmp = xmalloc(sizeof(SortRow) * c->rows.len);
        merge_sort(c->rows.items, tmp, c->rows.len, &sp);
        free(tmp);
    }
    int64_t produced = 0;
    for (size_t i = (size_t)offset; i < c->rows.len && limit != 0; i++) {
        out_row(out, c->rows.items[i].vals);
        if (limit > 0 && ++produced >= limit) break;
    }
    out_end_rows(out);
}

static bool where_ok(EvalCtx *ctx, Expr *where, bool *keep) {
    *keep = true;
    if (!where) return true;
    Value w;
    if (!eval_expr(ctx, where, &w)) return false;
    *keep = value_truth(w) == 1;
    return true;
}

static void set_row(EvalCtx *ctx, Table *t, size_t r) {
    if (!t) return;
    ctx->row = t->rows.items[r]->vals;
    ctx->rowid = t->rows.items[r]->rowid;
}

static bool select_buffered(Select *s, Table *t, ResultCol *rcs, int ncols, int *ref, EvalCtx *ctx,
                            int64_t limit, int64_t offset, Output *out) {
    Collector c;
    collector_init(&c, s, rcs, ncols, ref, ctx);
    bool ok = true;
    size_t nsrc = t ? t->rows.len : 1;
    for (size_t r = 0; r < nsrc && ok; r++) {
        set_row(ctx, t, r);
        bool keep;
        ok = where_ok(ctx, s->where, &keep);
        if (ok && keep) ok = collect_row(&c);
    }
    if (ok) collector_finish(&c, limit, offset, out);
    collector_free(&c);
    return ok;
}

/* ---- GROUP BY and aggregates ---- */

typedef VEC(Expr *) ExprList;

static bool has_aggregate(const Expr *e) {
    if (!e) return false;
    if (e->kind == EX_FUNC && aggregate_kind(e) != AGG_NONE) return true;
    if (has_aggregate(e->a) || has_aggregate(e->b) || has_aggregate(e->c)) return true;
    for (int i = 0; i < e->nargs; i++) {
        if (has_aggregate(e->args[i])) return true;
    }
    return false;
}

static void collect_aggs(Expr *e, ExprList *calls) {
    if (!e) return;
    if (e->kind == EX_FUNC && aggregate_kind(e) != AGG_NONE) {
        vec_push(calls, e);
        e->agg = (int)calls->len;
        return;
    }
    collect_aggs(e->a, calls);
    collect_aggs(e->b, calls);
    collect_aggs(e->c, calls);
    for (int i = 0; i < e->nargs; i++) collect_aggs(e->args[i], calls);
}

typedef struct Group {
    const Value *row;
    int64_t rowid;
    AggState *states;
} Group;

static bool select_grouped(Select *s, Table *t, ResultCol *rcs, int ncols, int *ref, EvalCtx *ctx,
                           int64_t limit, int64_t offset, Output *out) {
    Arena *a = ctx->arena;
    DbError *err = ctx->err;
    ExprList calls = {0};
    for (int i = 0; i < ncols; i++) collect_aggs(rcs[i].e, &calls);
    collect_aggs(s->having, &calls);
    for (int i = 0; i < s->norder; i++) {
        if (ref[i] < 0) collect_aggs(s->order[i].e, &calls);
    }
    BindScope scope = {t, rcs, ncols};
    for (int i = 0; i < s->ngroup; i++) {
        if (!bind_scoped(s->group[i], &scope, err)) {
            vec_free(&calls);
            return false;
        }
        if (has_aggregate(s->group[i])) {
            vec_free(&calls);
            return db_error(err, "misuse_of_aggregate", s->group[i]->off,
                            "aggregate functions are not allowed in the GROUP BY clause");
        }
    }
    if (!bind_scoped(s->having, &scope, err)) {
        vec_free(&calls);
        return false;
    }
    int nagg = (int)calls.len;
    AggKind *kinds = arena_alloc(a, sizeof(AggKind) * (size_t)(nagg + 1));
    for (int i = 0; i < nagg; i++) kinds[i] = aggregate_kind(calls.items[i]);

    VEC(Group) groups = {0};
    HashMap index;
    hm_init(&index, false);
    StrBuf key;
    sb_init(&key);
    Value *gvals = arena_alloc(a, sizeof(Value) * (size_t)(s->ngroup + 1));
    bool ok = true;
    size_t nsrc = t ? t->rows.len : 1;
    for (size_t r = 0; r < nsrc && ok; r++) {
        set_row(ctx, t, r);
        bool keep;
        ok = where_ok(ctx, s->where, &keep);
        if (!ok || !keep) continue;
        for (int i = 0; i < s->ngroup && ok; i++) ok = eval_expr(ctx, s->group[i], &gvals[i]);
        if (!ok) break;
        distinct_key(&key, gvals, s->ngroup);
        void *slot = NULL;
        size_t g;
        if (hm_get(&index, key.buf, key.len, &slot)) {
            g = (size_t)(uintptr_t)slot - 1;
        } else {
            Group ng = {0};
            ng.states = arena_alloc(a, sizeof(AggState) * (size_t)(nagg + 1));
            vec_push(&groups, ng);
            g = groups.len - 1;
            hm_put(&index, key.buf, key.len, (void *)(uintptr_t)(g + 1));
        }
        groups.items[g].row = ctx->row;
        groups.items[g].rowid = ctx->rowid;
        for (int i = 0; i < nagg && ok; i++) {
            ok = agg_step(&groups.items[g].states[i], kinds[i], calls.items[i], ctx);
        }
    }
    sb_free(&key);
    hm_free(&index);
    if (ok && s->ngroup == 0 && groups.len == 0) {
        Group ng = {0};
        ng.states = arena_alloc(a, sizeof(AggState) * (size_t)(nagg + 1));
        if (t) ng.row = arena_alloc(a, sizeof(Value) * (size_t)(t->ncols + 1)); /* all NULL */
        vec_push(&groups, ng);
    }
    Collector c;
    collector_init(&c, s, rcs, ncols, ref, ctx);
    Value *agg_vals = arena_alloc(a, sizeof(Value) * (size_t)(nagg + 1));
    for (size_t g = 0; g < groups.len && ok; g++) {
        Group *gr = &groups.items[g];
        for (int i = 0; i < nagg && ok; i++) ok = agg_final(&gr->states[i], kinds[i], calls.items[i], ctx, &agg_vals[i]);
        if (!ok) break;
        ctx->row = gr->row;
        ctx->rowid = gr->rowid;
        ctx->agg_vals = agg_vals;
        bool keep;
        ok = where_ok(ctx, s->having, &keep);
        if (ok && keep) ok = collect_row(&c);
        ctx->agg_vals = NULL;
    }
    if (ok) collector_finish(&c, limit, offset, out);
    collector_free(&c);
    for (size_t g = 0; g < groups.len; g++) {
        for (int i = 0; i < nagg; i++) agg_free(&groups.items[g].states[i]);
    }
    vec_free(&groups);
    vec_free(&calls);
    return ok;
}

static bool eval_int(EvalCtx *ctx, Expr *e, int64_t *out) {
    Value v;
    if (!bind_expr(e, NULL, ctx->err) || !eval_expr(ctx, e, &v)) return false;
    *out = value_as_int(v);
    return true;
}

/* read_vectors('file.f32', dims): rows (n, v) from raw little-endian
 * float32 data. Returns a temporary table the caller frees. */
static Table *read_vectors(Select *s, EvalCtx *ctx) {
    DbError *err = ctx->err;
    if (s->nfrom_args != 2) {
        db_error(err, "wrong_argument_count", s->from_off, "read_vectors() takes 2 arguments");
        db_error_hint(err, "read_vectors('file.f32', dimensions)");
        return NULL;
    }
    Value path, dims;
    if (!bind_expr(s->from_args[0], NULL, err) || !bind_expr(s->from_args[1], NULL, err) ||
        !eval_expr(ctx, s->from_args[0], &path) || !eval_expr(ctx, s->from_args[1], &dims)) {
        return NULL;
    }
    int64_t d = value_as_int(dims);
    if (path.type != VT_TEXT || d <= 0 || d > 65536) {
        db_error(err, "invalid_argument", s->from_off, "read_vectors(): expected a file name and dimensions > 0");
        return NULL;
    }
    char *fname = arena_strndup(ctx->arena, path.u.s, path.n);
    FILE *f = fopen(fname, "rb");
    if (!f) {
        db_error(err, "io_error", s->from_args[0]->off, "read_vectors(): cannot open %s", fname);
        return NULL;
    }
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    size_t row_bytes = (size_t)d * sizeof(float);
    if (size < 0 || (size_t)size % row_bytes) {
        fclose(f);
        db_error(err, "vector_dimension_mismatch", s->from_args[1]->off,
                 "read_vectors(): file size %ld is not a multiple of %lld floats", size, (long long)d);
        db_error_hint(err, "check the number of dimensions");
        return NULL;
    }
    Table *t = table_new("read_vectors");
    table_add_column(t, "n", "INTEGER");
    table_add_column(t, "v", "");
    float *buf = xmalloc(row_bytes);
    size_t count = (size_t)size / row_bytes;
    vec_reserve(&t->rows, count);
    for (size_t i = 0; i < count; i++) {
        if (fread(buf, 1, row_bytes, f) != row_bytes) break;
        Value vals[2];
        vals[0] = v_int((int64_t)i);
        vals[1].type = VT_VECTOR;
        vals[1].n = (uint32_t)d;
        vals[1].u.v = buf;
        table_insert(t, vals);
    }
    free(buf);
    fclose(f);
    return t;
}

static bool exec_select_on(Db *db, Select *s, Table *t, Output *out, DbError *err);

static bool exec_select(Db *db, Select *s, Output *out, DbError *err) {
    if (s->from && s->from_func) {
        EvalCtx ctx = {.arena = &db->stmt_arena, .err = err};
        if (ascii_casecmp_n(s->from, strlen(s->from), "read_vectors", 12) != 0) {
            return db_error(err, "no_such_table", s->from_off, "no such table-valued function: %s", s->from);
        }
        Table *t = read_vectors(s, &ctx);
        if (!t) return false;
        bool ok = exec_select_on(db, s, t, out, err);
        table_free(t);
        return ok;
    }
    Table *t = NULL;
    if (s->from) {
        t = catalog_find(&db->catalog, s->from);
        if (!t && ascii_casecmp_n(s->from, strlen(s->from), "minidb_methods", 14) == 0) {
            Table *mt = table_new("minidb_methods");
            table_add_column(mt, "area", "TEXT");
            table_add_column(mt, "name", "TEXT");
            table_add_column(mt, "is_default", "INTEGER");
            table_add_column(mt, "note", "TEXT");
            for (size_t i = 0; i < sizeof methods / sizeof *methods; i++) {
                const MethodInfo *m = &methods[i];
                Value vals[4] = {v_text(m->area, (uint32_t)strlen(m->area)),
                                 v_text(m->name, (uint32_t)strlen(m->name)),
                                 v_int(strcmp(default_method(m->area), m->name) == 0),
                                 v_text(m->note, (uint32_t)strlen(m->note))};
                table_insert(mt, vals);
            }
            bool ok = exec_select_on(db, s, mt, out, err);
            table_free(mt);
            return ok;
        }
        if (!t) return db_error(err, "no_such_table", s->from_off, "no such table: %s", s->from);
    }
    return exec_select_on(db, s, t, out, err);
}

static bool exec_select_on(Db *db, Select *s, Table *t, Output *out, DbError *err) {
    Arena *a = &db->stmt_arena;
    EvalCtx ctx = {.arena = a, .err = err};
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
    BindScope where_scope = {t, rcs, ncols};
    if (!bind_scoped(s->where, &where_scope, err)) return false;
    int64_t limit = -1, offset = 0;
    if (s->limit && !eval_int(&ctx, s->limit, &limit)) return false;
    if (s->offset && !eval_int(&ctx, s->offset, &offset)) return false;
    if (offset < 0) offset = 0;

    const char **names = arena_alloc(a, sizeof(char *) * (size_t)(ncols + 1));
    Value *row = arena_alloc(a, sizeof(Value) * (size_t)(ncols + 1));
    for (int i = 0; i < ncols; i++) names[i] = result_name(&rcs[i], t);
    out_begin_rows(out, ncols, names);

    size_t nsrc = t ? t->rows.len : 1;
    bool grouped = s->ngroup > 0 || s->having;
    for (int i = 0; i < ncols && !grouped; i++) grouped = has_aggregate(rcs[i].e);
    for (int i = 0; i < s->norder && !grouped; i++) grouped = has_aggregate(s->order[i].e);
    if (grouped || s->norder || s->distinct) {
        int *ref = arena_alloc(a, sizeof(int) * (size_t)(s->norder + 1));
        if (!resolve_order(s, t, rcs, ncols, ref, err)) return false;
        if (grouped) return select_grouped(s, t, rcs, ncols, ref, &ctx, limit, offset, out);
        return select_buffered(s, t, rcs, ncols, ref, &ctx, limit, offset, out);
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

static void drop_table_indexes(Db *db, const char *table);

static bool exec_drop_table(Db *db, DropTable *d, Output *out, DbError *err) {
    if (!catalog_find(&db->catalog, d->name)) {
        if (d->if_exists) {
            out_changes(out, 0);
            return true;
        }
        return db_error(err, "no_such_table", d->name_off, "no such table: %s", d->name);
    }
    drop_table_indexes(db, d->name);
    catalog_drop(&db->catalog, d->name);
    out_changes(out, 0);
    return true;
}

/* Converts a value for storing in column c: affinity, and JSON text to
 * vectors (with a dimension check) for VECTOR(n) columns. */
static bool convert_for_column(Arena *a, const Column *c, Value v, Value *out, DbError *err,
                               uint32_t off) {
    if (c->vec_dims > 0 && v.type == VT_TEXT) {
        if (!vector_from_json(a, v.u.s, v.n, &v, err, off)) return false;
    }
    if (c->vec_dims > 0 && v.type == VT_VECTOR && (int)v.n != c->vec_dims) {
        db_error(err, "vector_dimension_mismatch", off, "column %s expects %d dimensions, got %u",
                 c->name, c->vec_dims, v.n);
        db_error_hint(err, "expected %d dimensions, got %u", c->vec_dims, v.n);
        return false;
    }
    *out = apply_affinity(a, v, c->aff);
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
            if (!convert_for_column(a, &t->cols[target[i]], v, &vals[target[i]], err, e->off)) {
                return false;
            }
        }
        rows[r] = vals;
    }
    for (int r = 0; r < ins->nrows; r++) table_insert(t, rows[r]);
    out_changes(out, ins->nrows);
    return true;
}

static bool exec_create_vector_index(Db *db, VecIndexDef *d, Output *out, DbError *err) {
    if (hm_get(&db->vindexes, d->name, strlen(d->name), NULL)) {
        return db_error(err, "index_exists", d->name_off, "index %s already exists", d->name);
    }
    Table *t = catalog_find(&db->catalog, d->table);
    if (!t) return db_error(err, "no_such_table", d->table_off, "no such table: %s", d->table);
    int col = table_find_column(t, d->column);
    if (col < 0) {
        db_error(err, "no_such_column", d->column_off, "no such column: %s", d->column);
        column_list_hint(err, t);
        return false;
    }
    if (t->cols[col].vec_dims <= 0) {
        db_error(err, "syntax_error", d->column_off, "column %s is not a VECTOR column", d->column);
        db_error_hint(err, "vector indexes need a column declared as VECTOR(n)");
        return false;
    }
    bool l2 = ascii_casecmp_n(d->metric, strlen(d->metric), "l2", 2) == 0;
    bool cos = ascii_casecmp_n(d->metric, strlen(d->metric), "cosine", 6) == 0;
    if (!l2 && !cos) {
        db_error(err, "syntax_error", d->metric_off, "unknown metric: %s", d->metric);
        db_error_hint(err, "expected METRIC cosine or METRIC l2");
        return false;
    }
    const char *want = d->method ? d->method : default_method("vector_index");
    const char *method = NULL;
    for (size_t i = 0; i < sizeof methods / sizeof *methods; i++) {
        if (strcmp(methods[i].area, "vector_index") == 0 &&
            ascii_casecmp_n(methods[i].name, strlen(methods[i].name), want, strlen(want)) == 0) {
            method = methods[i].name;
        }
    }
    if (!method) {
        db_error(err, "no_such_method", d->method ? d->method_off : d->name_off,
                 "no such vector_index method: %s", want);
        db_error_hint(err, "methods for vector_index: flat");
        return false;
    }
    VecIndex *vi = xcalloc(1, sizeof(VecIndex));
    vi->name = xstrndup(d->name, strlen(d->name));
    vi->table = xstrndup(t->name, strlen(t->name));
    vi->col = col;
    vi->l2 = l2;
    vi->method = method;
    hm_put(&db->vindexes, d->name, strlen(d->name), vi);
    out_changes(out, 0);
    return true;
}

static bool exec_drop_index(Db *db, DropIndex *d, Output *out, DbError *err) {
    void *v = NULL;
    if (!hm_remove(&db->vindexes, d->name, strlen(d->name), &v)) {
        if (d->if_exists) {
            out_changes(out, 0);
            return true;
        }
        return db_error(err, "no_such_index", d->name_off, "no such index: %s", d->name);
    }
    VecIndex *vi = v;
    free(vi->name);
    free(vi->table);
    free(vi);
    out_changes(out, 0);
    return true;
}

/* Drops the vector indexes of a table that is being dropped. */
static void drop_table_indexes(Db *db, const char *table) {
    for (;;) {
        size_t it = 0;
        const HmEntry *he;
        VecIndex *hit = NULL;
        while (hm_next(&db->vindexes, &it, &he)) {
            VecIndex *vi = he->value;
            if (ascii_casecmp_n(vi->table, strlen(vi->table), table, strlen(table)) == 0) hit = vi;
        }
        if (!hit) return;
        hm_remove(&db->vindexes, hit->name, strlen(hit->name), NULL);
        free(hit->name);
        free(hit->table);
        free(hit);
    }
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
        case ST_CREATE_VECTOR_INDEX: ok = exec_create_vector_index(db, st->vindex, out, &err); break;
        case ST_DROP_INDEX: ok = exec_drop_index(db, st->drop_index, out, &err); break;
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
