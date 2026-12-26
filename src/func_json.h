/* JSON SQL functions (func_json.c, over jsonv.h). */
#ifndef MINIDB_FUNC_JSON_H
#define MINIDB_FUNC_JSON_H

#include "functions.h"
#include "strbuf.h"

extern const FuncDef json_functions[];
extern const size_t n_json_functions;

/* Forget the JSON marks of the last statement (db_execute). */
void json_statement_start(void);
/* The marks of JSON texts put aside, and back: what is computed between is
 * no part of the running statement (xvals.c). */
typedef struct JsonMarks {
    const char **at;
    size_t cap, n;
    const char **log;
    size_t nlog, caplog;
} JsonMarks;
void json_marks_push(JsonMarks *was);
void json_marks_pop(const JsonMarks *was);
void json_free_marks(void);
/* Marks text (by its address) as made by a JSON function. */
void json_mark(const char *p);
/* jsonput.c: v as JSON after what sb has (is_json: a text that is JSON as
 * jv_write writes it, or json_pretty). False, nothing written: it takes the
 * tree (a blob, a vector, a real of more than 15 digits). */
bool json_put(StrBuf *sb, Arena *a, Value v, bool is_json);
void json_put_text(StrBuf *sb, const char *s, size_t n);
/* An empty buffer for a text that is copied at once: the next call that makes JSON uses it again. */
StrBuf *json_scratch(void);
void json_unmark(const char *p);
/* The marks made after the first `since` of json_marks_made() whose texts are
 * gone go too: other texts may come to stand at their addresses. */
size_t json_marks_made(void);
void json_marks_drop(size_t since, bool (*gone)(void *ud, const char *p), void *ud);
/* v was made by a JSON function (SQLite's JSON subtype). */
bool json_is_marked(Value v);
/* v as a text that no JSON function made (a copy, if one did). */
Value json_plain(Arena *a, Value v);
/* left -> right (sql = false: JSON text) and left ->> right (SQL value). */
bool json_arrow(EvalCtx *ctx, const Expr *e, Value left, Value right, bool sql, Value *out);
/* json_group_array / json_group_object: one element into sb (count = the
 * elements so far, this one included); the result around the body. */
bool json_agg_append(EvalCtx *ctx, const Expr *call, StrBuf *sb, bool object, Value v, Value val, int64_t count);
Value json_agg_result(EvalCtx *ctx, const Expr *call, const char *body, size_t n, bool object);
/* The tree of a JSON text, or of a blob: JSONB, or a text's bytes; NULL: malformed. */
struct Jv *json_tree_of(EvalCtx *ctx, Value v);
/* v as a JSONB blob. */
Value jsonb_result(EvalCtx *ctx, const struct Jv *v);

#endif
