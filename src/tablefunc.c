/* Table-valued functions in FROM: see exec_int.h. */
#include "exec_int.h"
#include "jsonskim.h"
#include "jsonv.h"
#include "func_json.h"
#include "pragma.h"
#include "rows.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

static Table *vectors_table(void) {
    Table *t = table_new("read_vectors");
    table_add_column(t, "n", "INTEGER");
    table_add_column(t, "v", "");
    return t;
}

/* read_vectors('file.f32', dims): rows (n, v) from raw little-endian
 * float32 data. Returns a temporary table the caller frees. */
static Table *read_vectors(FromItem *s, EvalCtx *ctx) {
    DbError *err = ctx->err;
    if (s->nargs != 2) {
        db_error(err, "wrong_argument_count", s->off, "read_vectors() takes 2 arguments");
        db_error_hint(err, "read_vectors('file.f32', dimensions)");
        return NULL;
    }
    Value path, dims;
    if (!bind_expr(s->args[0], NULL, err) || !bind_expr(s->args[1], NULL, err) ||
        !eval_expr(ctx, s->args[0], &path) || !eval_expr(ctx, s->args[1], &dims)) {
        return NULL;
    }
    if (((Db *)ctx->db)->dry && (path.type == VT_NULL || dims.type == VT_NULL)) return vectors_table(); /* (prepare: no values yet) */
    int64_t d = value_as_int(dims);
    if (path.type != VT_TEXT || d <= 0 || d > 65536) {
        db_error(err, "syntax_error", s->off, "read_vectors(): expected a file name and dimensions > 0");
        db_error_hint(err, "expected read_vectors('file.f32', dims) with dims from 1 to 65536");
        return NULL;
    }
    char *fname = arena_strndup(ctx->arena, path.u.s, path.n);
    FILE *f = fopen(fname, "rb");
    if (!f) {
        db_error(err, "internal_error", s->args[0]->off, "read_vectors(): cannot open %s", fname);
        db_error_hint(err, "check the path (relative paths start at the current directory) and that it is readable");
        return NULL;
    }
    /* 1 MB reads: stdio's 4 KB buffer made ~375 read() calls per
     * 1000 vectors of 384 dimensions (glibc ignores the size without a
     * buffer of ours) */
    char *iobuf = xmalloc(1 << 20);
    setvbuf(f, iobuf, _IOFBF, 1 << 20);
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    size_t row_bytes = (size_t)d * sizeof(float);
    if (size < 0 || (size_t)size % row_bytes) {
        fclose(f);
        free(iobuf);
        db_error(err, "vector_dimension_mismatch", ERR_AT_STATEMENT,
                 "read_vectors(): file size %ld is not a multiple of %lld floats", size, (long long)d);
        db_error_hint(err, "check the number of dimensions");
        return NULL;
    }
    Table *t = vectors_table();
    size_t count = (size_t)size / row_bytes;
    rows_reserve(t, count);
    /* the rows' vectors point into the file mapped (no copy of them all
     * besides the one an INSERT makes: half the memory of a large load) */
    void *map = size > 0 ? mmap(NULL, (size_t)size, PROT_READ, MAP_PRIVATE, fileno(f), 0) : MAP_FAILED;
    if (map != MAP_FAILED) {
        madvise(map, (size_t)size, MADV_SEQUENTIAL);
        t->mapped = map;
        t->mapped_len = (size_t)size;
    }
    float *buf = map == MAP_FAILED ? xmalloc(row_bytes) : NULL;
    RowBulk bulk = {0};
    for (size_t i = 0; i < count; i++) {
        Value vals[2];
        vals[0] = v_int((int64_t)i);
        vals[1].type = VT_VECTOR;
        vals[1].n = (uint32_t)d;
        if (buf && fread(buf, 1, row_bytes, f) != row_bytes) break;
        vals[1].u.v = buf ? buf : (const float *)(const void *)((const char *)map + i * row_bytes);
        table_insert_bulk(&bulk, t, vals, (int64_t)i + 1);
    }
    row_bulk_end(&bulk);
    free(buf);
    fclose(f);
    free(iobuf);
    return t;
}

typedef struct EachCtx {
    Table *t;
    EvalCtx *ctx;
    bool binary; /* arrays and objects as JSONB */
    bool ids, paths; /* those columns are read */
} EachCtx;

static void each_row(void *ud, const Jv *v, Value key, int64_t id, int64_t parent, const char *fullkey, size_t fklen,
                     const char *path, size_t plen) {
    EachCtx *ec = ud;
    Value vals[8];
    bool container = v->t == JV_ARRAY || v->t == JV_OBJECT;
    vals[0] = key;
    vals[1] = container && ec->binary ? jsonb_result(ec->ctx, v) : jv_to_sql(ec->ctx->arena, v);
    const char *tn = jv_type_name(v);
    vals[2] = v_text(tn, (uint32_t)strlen(tn));
    vals[3] = container ? v_null() : vals[1];
    vals[4] = ec->ids ? v_int(id) : v_null();
    vals[5] = parent < 0 || !ec->ids ? v_null() : v_int(parent);
    vals[6] = ec->paths ? v_text(fullkey, (uint32_t)fklen) : v_null();
    vals[7] = ec->paths ? v_text(path, (uint32_t)plen) : v_null();
    table_insert(ec->t, vals);
    /* the value of an array or object stays JSON for JSON functions that
     * read it in this statement (the row is not moved) */
    if (container && !ec->binary) json_mark(ec->t->rows.items[ec->t->rows.len - 1]->vals[1].u.s);
}

/* json_each, json_tree, jsonb_each, jsonb_tree: false if s is another one. */
static bool is_each(const FromItem *s, bool *tree, bool *binary) {
    static const char *const names[] = {"json_each", "json_tree", "jsonb_each", "jsonb_tree"};
    for (int i = 0; i < 4; i++) {
        if (ascii_casecmp_n(s->name, strlen(s->name), names[i], strlen(names[i])) != 0) continue;
        *tree = i % 2, *binary = i >= 2;
        return true;
    }
    return false;
}

/* The rows of json_each(doc, path) from the one array or object at the path,
 * without a tree of the rest of the text. False: not so plain (jsonskim.h). */
static bool each_skimmed(EvalCtx *ctx, Value doc, Value path, EachCtx *ec) {
    SkimStep step[SKIM_STEPS];
    Jv at;
    if (ec->ids || doc.type != VT_TEXT || path.type != VT_TEXT) return false;
    const int n = json_skim_path(path.u.s, path.n, step);
    if (n < 1) return false; /* (all of it is read anyway) */
    const SkimRc rc = json_skim(doc.u.s, doc.n, step, n, &at);
    if (rc != SKIM_FOUND) return rc == SKIM_NONE;
    if (at.t != JV_ARRAY && at.t != JV_OBJECT) {
        each_row(ec, &at, v_null(), 0, -1, path.u.s, path.n, path.u.s, path.n);
        return true;
    }
    const Jv *j = jv_parse(ctx->arena, at.s, at.n, NULL);
    if (j) jv_each(ctx->arena, j, path.u.s, path.n, ec->paths, each_row, ec);
    return j != NULL;
}

/* json_each(json [, path]) / json_tree(json [, path]): one row per
 * element (key, value, type, atom, id, parent, fullkey, path), into t (it has
 * none yet). */
static bool each_rows(FromItem *s, EvalCtx *ctx, bool tree, bool binary, Table *t) {
    DbError *err = ctx->err;
    const char *fname = binary ? (tree ? "jsonb_tree" : "jsonb_each") : tree ? "json_tree" : "json_each";
    if (s->nargs < 1 || s->nargs > 2) {
        db_error(err, "wrong_argument_count", s->off, "%s() takes 1 or 2 arguments", fname);
        db_error_hint(err, "%s(json) or %s(json, path)", fname, fname);
        return false;
    }
    Value doc, path = v_text("$", 1);
    /* (a lateral call's args are bound to the FROM items before it) */
    if ((!s->lateral && !bind_expr(s->args[0], NULL, err)) || !eval_expr(ctx, s->args[0], &doc)) return false;
    if (s->nargs > 1 &&
        ((!s->lateral && !bind_expr(s->args[1], NULL, err)) || !eval_expr(ctx, s->args[1], &path))) {
        return false;
    }
    if (doc.type == VT_NULL || path.type == VT_NULL) return true;
    const bool *used = s->lateral ? s->used : NULL; /* (known when all is bound: joins bind their subqueries first) */
    EachCtx ec = {t, ctx, binary, !used || used[4] || used[5], !used || used[6] || used[7]};
    if (!tree && each_skimmed(ctx, doc, path, &ec)) {
        for (size_t i = 0; i < t->rows.len; i++) t->rows.items[i]->rowid--;
        return true;
    }
    Jv *j = json_tree_of(ctx, doc);
    if (!j) {
        db_error(err, "syntax_error", s->args[0]->off, "malformed JSON");
        db_error_hint(err, "expected JSON text such as '{\"a\": 1}' or '[1, 2]'");
        return false;
    }
    Value pt = value_to_text(ctx->arena, path);
    if (jv_walk(ctx->arena, j, pt.u.s, pt.n, tree, each_row, &ec) == JV_PATHERR) {
        db_error(err, "syntax_error", s->args[1]->off, "bad JSON path: '%.*s'", (int)pt.n, pt.u.s);
        db_error_hint(err, "a JSON path starts with $, then .key, .\"key\", [index] or [#-n], e.g. '$.a[0]'");
        return false;
    }
    for (size_t i = 0; i < t->rows.len; i++) t->rows.items[i]->rowid--; /* (SQLite counts them from 0) */
    return true;
}

bool table_function_refills(const FromItem *s) {
    bool tree, binary;
    return is_each(s, &tree, &binary);
}

bool table_function_again(FromItem *s, EvalCtx *ctx, Table *t, bool *ok) {
    bool tree = false, binary = false;
    if (!is_each(s, &tree, &binary)) return false;
    t->rows.len = 0;
    t->last_rowid = 0;
    table_touch(t);
    *ok = each_rows(s, ctx, tree, binary, t);
    return true;
}

enum { SERIES_ROWS_MAX = 20 * 1000 * 1000 };

static bool is_series(const FromItem *s) { return ascii_casecmp_n(s->name, strlen(s->name), "generate_series", 15) == 0; }

/* generate_series(start [, stop [, step]]) as SQLite's shell has it
 * (series.html): value from start on by step up to stop. */
static Table *series_fn(FromItem *s, EvalCtx *ctx) {
    if (s->nargs < 1 || s->nargs > 3) {
        db_error(ctx->err, "wrong_argument_count", s->off, s->nargs ? "too many arguments on generate_series() - max 3" : "first argument to \"generate_series()\" missing or unusable");
        db_error_hint(ctx->err, "generate_series(start, stop [, step])");
        return NULL;
    }
    int64_t a[3] = {0, 4294967295, 1};
    bool null = false;
    for (int i = 0; i < s->nargs; i++) {
        Value v;
        if ((!s->lateral && !bind_expr(s->args[i], NULL, ctx->err)) || !eval_expr(ctx, s->args[i], &v)) return NULL;
        null |= v.type == VT_NULL;
        const Value n = value_to_numeric(v);
        a[i] = n.type == VT_INT ? n.u.i : n.type == VT_REAL ? value_cast(ctx->arena, n, AFF_INTEGER).u.i : 0;
    }
    Table *t = table_function_shape(s);
    const int64_t step = a[2] ? a[2] : 1;
    if (null || (step > 0 ? a[0] > a[1] : a[0] < a[1])) return t;
    const uint64_t span = step > 0 ? (uint64_t)a[1] - (uint64_t)a[0] : (uint64_t)a[0] - (uint64_t)a[1];
    const uint64_t n = span / (step > 0 ? (uint64_t)step : -(uint64_t)step);
    if (n >= SERIES_ROWS_MAX) {
        table_free(t);
        db_error(ctx->err, "too_complex", s->off, "generate_series() would have more than %d rows", SERIES_ROWS_MAX);
        db_error_hint(ctx->err, s->nargs < 2 ? "without a second argument it goes on to 4294967295: say where it stops" : "take a step, or several statements");
        return NULL;
    }
    RowBulk bulk = {0};
    for (uint64_t i = 0; i <= n; i++) {
        const Value v = v_int((int64_t)((uint64_t)a[0] + i * (uint64_t)step));
        table_insert_bulk(&bulk, t, &v, (int64_t)i + 1);
    }
    row_bulk_end(&bulk);
    return t;
}

/* pragma_<listing>: its kind (pragma_list_kind), else -1. */
int pragma_kind_of(const char *name) {
    size_t n = strlen(name);
    if (n <= 7 || ascii_casecmp_n(name, 7, "pragma_", 7) != 0) return -1;
    return pragma_list_kind(name + 7, n - 7);
}

Table *table_function_shape(const FromItem *s) {
    bool tree = false, binary = false;
    if (is_each(s, &tree, &binary)) {
        Table *t = table_new(binary ? (tree ? "jsonb_tree" : "jsonb_each") : tree ? "json_tree" : "json_each");
        static const char *const cols[] = {"key", "value", "type", "atom", "id", "parent", "fullkey", "path"};
        for (int i = 0; i < 8; i++) table_add_column(t, cols[i], "");
        return t;
    }
    if (ascii_casecmp_n(s->name, strlen(s->name), "read_vectors", 12) == 0) {
        Table *t = table_new("read_vectors");
        table_add_column(t, "n", "INTEGER");
        table_add_column(t, "v", "");
        return t;
    }
    if (is_series(s)) {
        Table *t = table_new("generate_series");
        table_add_column(t, "value", "INTEGER");
        return t;
    }
    int kind = pragma_kind_of(s->name);
    if (kind >= 0) {
        Table *t = table_new(s->name);
        int ncols;
        const char *const *cols = pragma_list_cols(kind, &ncols);
        for (int i = 0; i < ncols; i++) table_add_column(t, cols[i], "");
        return t;
    }
    return NULL;
}

static void info_row(void *ud, const Value *row) { table_insert(ud, row); }

/* pragma_table_info(name) etc.: the rows of PRAGMA table_info(name). */
static Table *table_info_fn(FromItem *s, EvalCtx *ctx, int kind) {
    if (s->nargs > 2 || (!s->nargs && !pragma_list_alone(kind))) {
        db_error(ctx->err, "wrong_argument_count", s->off, "%s() takes 1 or 2 arguments", s->name);
        db_error_hint(ctx->err, "%s('name')", s->name);
        return NULL;
    }
    Value v = v_null();
    if (s->nargs && ((!s->lateral && !bind_expr(s->args[0], NULL, ctx->err)) || !eval_expr(ctx, s->args[0], &v))) return NULL;
    Table *t = table_function_shape(s);
    const char *name = v.type == VT_TEXT ? arena_strndup(ctx->arena, v.u.s, v.n) : NULL;
    if (!pragma_list_rows(ctx->db, kind, name, info_row, t, ctx->err)) {
        table_free(t);
        return NULL;
    }
    return t;
}

bool no_table_function(const FromItem *s, DbError *err) {
    static const char *const names[] = {"json_each", "json_tree", "jsonb_each", "jsonb_tree", "generate_series", "read_vectors", "pragma_table_info", "pragma_table_xinfo",
                                        "pragma_table_list", "pragma_index_list", "pragma_index_info", "pragma_index_xinfo",
                                        "pragma_foreign_key_list", "pragma_foreign_key_check", "pragma_function_list", "pragma_database_list"};
    db_error(err, "no_such_table", s->off, "no such table-valued function: %s", s->name);
    NameHint h;
    name_hint_init(&h, s->name);
    for (size_t i = 0; i < sizeof names / sizeof *names; i++) name_hint_add(&h, names[i]);
    name_hint_set(&h, err, "table-valued functions");
    return false;
}

Table *table_function(FromItem *s, EvalCtx *ctx) {
    bool tree = false, binary = false;
    if (is_each(s, &tree, &binary)) {
        Table *t = table_function_shape(s);
        if (each_rows(s, ctx, tree, binary, t)) return t;
        table_free(t);
        return NULL;
    }
    if (is_series(s)) return series_fn(s, ctx);
    int kind = pragma_kind_of(s->name);
    if (kind >= 0) { /* (some of the listings are the main session's own) */
        return db_serial_only(ctx->db, ctx->err, s->off) ? NULL : table_info_fn(s, ctx, kind);
    }
    if (ascii_casecmp_n(s->name, strlen(s->name), "read_vectors", 12) != 0) {
        no_table_function(s, ctx->err);
        return NULL;
    }
    return read_vectors(s, ctx);
}
