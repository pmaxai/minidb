/* Table-valued functions in FROM: see exec_int.h. */
#include "exec_int.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

Table *table_function(Select *s, EvalCtx *ctx) {
    if (ascii_casecmp_n(s->from, strlen(s->from), "read_vectors", 12) != 0) {
        db_error(ctx->err, "no_such_table", s->from_off, "no such table-valued function: %s", s->from);
        return NULL;
    }
    return read_vectors(s, ctx);
}
