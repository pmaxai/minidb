/* Table-valued functions in FROM: see exec_int.h. */
#include "exec_int.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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
    free(iobuf);
    return t;
}

Table *table_function(FromItem *s, EvalCtx *ctx) {
    if (ascii_casecmp_n(s->name, strlen(s->name), "read_vectors", 12) != 0) {
        db_error(ctx->err, "no_such_table", s->off, "no such table-valued function: %s", s->name);
        return NULL;
    }
    return read_vectors(s, ctx);
}
