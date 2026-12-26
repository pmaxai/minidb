/* JSON SQL functions (SPEC stage 13): json, json_valid, json_type,
 * json_extract, json_array, json_object, json_array_length, json_set,
 * json_insert, json_replace, json_remove, json_quote, the -> and ->>
 * operators, and the json_group_array / json_group_object steps; under
 * their jsonb_ names they give SQLite's binary JSON (jsonb.c), which all of
 * them take, too.
 *
 * JSON subtype: SQLite marks a value made by a JSON function so that an
 * enclosing JSON function inserts it as JSON, not as a string. Here the
 * text pointers of such results are kept in a per-statement set (texts
 * are not moved or reused within a statement; a value copied into a row
 * loses the mark, as in SQLite).
 *
 * Ownership: results live in the statement arena. */
#include "func_json.h"

#include "func_more.h"
#include "jsonskim.h"
#include "jsonv.h"
#include "strbuf.h"
#include "util.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>

/* ---- the JSON subtype marks ---- */

static _Thread_local const char **marks;
static _Thread_local size_t marks_cap, marks_n;
static _Thread_local VEC(const char *) marks_log; /* all of them in the order they were made */

static _Thread_local StrBuf made; /* the text that a call puts together */

void json_statement_start(void) {
    if (marks_n) memset(marks, 0, sizeof *marks * marks_cap);
    marks_n = 0;
    marks_log.len = 0;
}

void json_marks_push(JsonMarks *was) {
    *was = (JsonMarks){marks, marks_cap, marks_n, marks_log.items, marks_log.len, marks_log.cap};
    marks = NULL;
    marks_cap = marks_n = 0;
    marks_log.items = NULL;
    marks_log.len = marks_log.cap = 0;
}

void json_marks_pop(const JsonMarks *was) {
    free(marks);
    vec_free(&marks_log);
    marks = was->at;
    marks_cap = was->cap;
    marks_n = was->n;
    marks_log.items = was->log;
    marks_log.len = was->nlog;
    marks_log.cap = was->caplog;
}

static size_t mark_slot(const char *p) {
    uintptr_t h = (uintptr_t)p;
    h ^= h >> 17;
    h *= 0x9E3779B97F4A7C15ull;
    return (size_t)(h >> 20) & (marks_cap - 1);
}

void json_mark(const char *p) {
    if (!p) return;
    if ((marks_n + 1) * 2 > marks_cap) {
        size_t oc = marks_cap;
        const char **old = marks;
        marks_cap = oc ? oc * 2 : 256;
        marks = xcalloc(marks_cap, sizeof *marks);
        for (size_t k = 0; k < oc; k++) {
            if (!old[k]) continue;
            size_t i = mark_slot(old[k]);
            while (marks[i]) i = (i + 1) & (marks_cap - 1);
            marks[i] = old[k];
        }
        free(old);
    }
    size_t i = mark_slot(p);
    while (marks[i] && marks[i] != p) i = (i + 1) & (marks_cap - 1);
    if (!marks[i]) {
        marks[i] = p;
        marks_n++;
        vec_push(&marks_log, p);
    }
}

void json_unmark(const char *p) {
    if (!marks_n || !p) return;
    size_t i = mark_slot(p);
    while (marks[i] != p) {
        if (!marks[i]) return;
        i = (i + 1) & (marks_cap - 1);
    }
    /* those after it move up, but none before its own place */
    for (size_t k = (i + 1) & (marks_cap - 1); marks[k]; k = (k + 1) & (marks_cap - 1)) {
        const size_t home = mark_slot(marks[k]);
        if (((k - home) & (marks_cap - 1)) < ((k - i) & (marks_cap - 1))) continue;
        marks[i] = marks[k];
        i = k;
    }
    marks[i] = NULL;
    marks_n--;
}

size_t json_marks_made(void) { return marks_log.len; }

void json_marks_drop(size_t since, bool (*gone)(void *ud, const char *p), void *ud) {
    size_t n = since;
    for (size_t i = since; i < marks_log.len; i++) {
        const char *p = marks_log.items[i];
        if (gone(ud, p)) json_unmark(p);
        else marks_log.items[n++] = p;
    }
    if (n < marks_log.len) marks_log.len = n;
}

bool json_is_marked(Value v) {
    if (v.type != VT_TEXT || !marks_cap) return false;
    size_t i = mark_slot(v.u.s);
    while (marks[i]) {
        if (marks[i] == v.u.s) return true;
        i = (i + 1) & (marks_cap - 1);
    }
    return false;
}

Value json_plain(Arena *a, Value v) {
    if (!marks_n || !json_is_marked(v)) return v;
    return v_text(arena_strndup(a, v.u.s, v.n), v.n);
}

void json_free_marks(void) {
    free(marks);
    vec_free(&marks_log);
    marks = NULL;
    marks_cap = marks_n = 0;
    sb_free(&made);
}

StrBuf *json_scratch(void) {
    if (made.cap > 1 << 20) sb_free(&made);
    sb_clear(&made);
    return &made;
}

/* ---- helpers ---- */

static bool malformed(EvalCtx *ctx, const Expr *call) {
    db_error(ctx->err, "syntax_error", call ? call->off : 0, "malformed JSON");
    db_error_hint(ctx->err, "expected JSON text such as '{\"a\": 1}' or '[1, 2]'");
    return false;
}

/* A blob that is no JSONB is read as a text, which ends at a 0 byte. */
static size_t text_bytes(Value v) {
    const char *end = v.type == VT_BLOB && v.n ? memchr(v.u.s, 0, v.n) : NULL;
    return end ? (size_t)(end - v.u.s) : v.n;
}

Jv *json_tree_of(EvalCtx *ctx, Value v) {
    if (v.type == VT_BLOB && jsonb_looks(v.u.s, v.n)) return jsonb_read(ctx->arena, v.u.s, v.n);
    if (v.type == VT_BLOB) return jv_parse(ctx->arena, v.u.s, text_bytes(v), NULL); /* (a text's bytes, as SQLite) */
    const Value t = value_to_text(ctx->arena, v);
    return jv_parse(ctx->arena, t.u.s, t.n, NULL);
}

/* The JSON tree of an argument; NULL with *isnull for SQL NULL, NULL
 * with an error for anything that is not JSON. */
static Jv *arg_json(EvalCtx *ctx, const Expr *call, Value v, bool *isnull) {
    *isnull = v.type == VT_NULL;
    if (*isnull) return NULL;
    Jv *j = json_tree_of(ctx, v);
    if (!j) malformed(ctx, call);
    return j;
}

/* Is it one of the functions that give JSONB? */
static bool binary(const Expr *call) { return call && call->name && strlen(call->name) > 4 && (call->name[4] | 0x20) == 'b'; }

Value jsonb_result(EvalCtx *ctx, const Jv *v) {
    StrBuf sb;
    sb_init(&sb);
    jsonb_write(&sb, v);
    char *p = arena_alloc_raw(ctx->arena, sb.len + 1);
    memcpy(p, sb.buf, sb.len);
    const Value r = v_blob(p, (uint32_t)sb.len);
    sb_free(&sb);
    return r;
}

static bool bad_path(EvalCtx *ctx, const Expr *call, Value t) {
    db_error(ctx->err, "syntax_error", call ? call->off : 0, "bad JSON path: '%.*s'", (int)t.n, t.u.s);
    db_error_hint(ctx->err, "a JSON path starts with $, then .key, .\"key\", [index] or [#-n], e.g. '$.a[0]'");
    return false;
}

/* The node at path value pv (*found NULL if not there); false on a bad path. */
static bool find_path(EvalCtx *ctx, const Expr *call, Jv *j, Value pv, Jv **found) {
    Value t = value_to_text(ctx->arena, pv);
    JvRc rc = jv_find(j, t.u.s, t.n, found);
    if (rc == JV_PATHERR) return bad_path(ctx, call, t);
    if (rc != JV_FOUND) *found = NULL;
    return true;
}

/* v as an array or object that is made anew: JSON5's forms in it go. */
static const Jv *plain_json(EvalCtx *ctx, const Expr *call, const Jv *v) {
    if (!binary(call)) return v; /* (jv_write does that) */
    StrBuf sb;
    sb_init(&sb);
    jv_write(&sb, v);
    const Jv *p = jv_parse(ctx->arena, arena_strndup(ctx->arena, sb.buf, sb.len), sb.len, NULL);
    sb_free(&sb);
    return p ? p : v;
}

/* JSON text of v as a marked text value (or JSONB, if call is jsonb_…). */
static Value json_result(EvalCtx *ctx, const Expr *call, const Jv *v) {
    if (binary(call)) return jsonb_result(ctx, v);
    StrBuf sb;
    sb_init(&sb);
    jv_write(&sb, v);
    Value r = v_text(arena_strndup(ctx->arena, sb.buf ? sb.buf : "", sb.len), (uint32_t)sb.len);
    sb_free(&sb);
    if (!call || !call->json_own) json_mark(r.u.s);
    return r;
}

/* The SQL value of a node (json_extract): arrays and objects marked. */
static Value sql_result(EvalCtx *ctx, const Expr *call, const Jv *v) {
    if (v->t == JV_ARRAY || v->t == JV_OBJECT) return json_result(ctx, call, v);
    return jv_to_sql(ctx->arena, v);
}

/* An SQL argument as JSON for json_array etc.; NULL (error set) for a blob
 * that is not JSONB. */
static Jv *value_json(EvalCtx *ctx, const Expr *call, Value v) {
    if (v.type == VT_BLOB && jsonb_looks(v.u.s, v.n)) {
        Jv *b = jsonb_read(ctx->arena, v.u.s, v.n);
        if (!b) malformed(ctx, call);
        return b;
    }
    Jv *j = jv_from_sql(ctx->arena, v, json_is_marked(v));
    if (!j) {
        db_error(ctx->err, "syntax_error", call ? call->off : 0, "JSON cannot hold BLOB values");
        db_error_hint(ctx->err, "convert the blob first, e.g. hex(x)");
    }
    return j;
}

/* json_extract's value at the steps of the plain text v into *out; false:
 * by the parser. */
static bool skimmed(EvalCtx *ctx, const Expr *call, Value v, const SkimStep *step, int nsteps, bool json, Value *out) {
    Jv at;
    if (v.type != VT_TEXT || nsteps < 0) return false;
    const SkimRc rc = json_skim(v.u.s, v.n, step, nsteps, &at);
    if (rc == SKIM_UNSURE) return false;
    *out = v_null();
    if (rc == SKIM_NONE) return true;
    const bool whole = at.t == JV_ARRAY || at.t == JV_OBJECT;
    if (!whole && !json) {
        *out = jv_to_sql(ctx->arena, &at);
        return true;
    }
    const Jv *j = whole ? jv_parse(ctx->arena, at.s, at.n, NULL) : &at;
    if (!j) return false;
    *out = json || call ? json_result(ctx, json ? NULL : call, j) : jv_to_sql(ctx->arena, j);
    return true;
}

/* ---- functions ---- */

static bool fn_json(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    (void)argc;
    bool isnull;
    if (binary(call) && argv[0].type == VT_BLOB && jsonb_looks(argv[0].u.s, argv[0].n)) { /* (as it is: not looked into) */
        *out = argv[0];
        return true;
    }
    Jv *j = arg_json(ctx, call, argv[0], &isnull);
    if (isnull) {
        *out = v_null();
        return true;
    }
    if (!j) return false;
    *out = json_result(ctx, call, j);
    return true;
}

static bool fn_json_valid(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    int64_t flags = 1;
    if (argc > 1) {
        flags = value_as_int_arg(argv[1]);
        if (flags < 1 || flags > 15) {
            db_error(ctx->err, "syntax_error", call->off, "FLAGS parameter to json_valid() must be between 1 and 15");
            db_error_hint(ctx->err, "1 = RFC 8259 JSON text, 2 = JSON5 text, 4/8 = JSONB");
            return false;
        }
    }
    if (argv[0].type == VT_NULL) {
        *out = v_null();
        return true;
    }
    if (argv[0].type == VT_BLOB && jsonb_looks(argv[0].u.s, argv[0].n)) {
        *out = v_int((flags & 4) || ((flags & 8) && !jsonb_error(ctx->arena, argv[0].u.s, argv[0].n)));
        return true;
    }
    const Value t = argv[0].type == VT_BLOB ? argv[0] : value_to_text(ctx->arena, argv[0]);
    Jv at;
    if (t.type == VT_TEXT && (flags & 3) && json_skim(t.u.s, t.n, NULL, 0, &at) != SKIM_UNSURE) {
        *out = v_int(1);
        return true;
    }
    bool json5 = false;
    Jv *j = jv_parse(ctx->arena, t.u.s, text_bytes(t), &json5);
    bool ok = j && ((flags & 2) || ((flags & 1) && !json5));
    *out = v_int(ok);
    return true;
}

static bool fn_json_error_position(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    (void)call, (void)argc;
    *out = v_null();
    if (argv[0].type == VT_NULL) return true;
    const bool blob = argv[0].type == VT_BLOB, json_blob = blob && jsonb_looks(argv[0].u.s, argv[0].n);
    const Value t = blob ? argv[0] : value_to_text(ctx->arena, argv[0]);
    *out = v_int((int64_t)(json_blob ? jsonb_error(ctx->arena, t.u.s, t.n) : jv_error(ctx->arena, t.u.s, text_bytes(t))));
    return true;
}

static bool fn_json_type(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    bool isnull;
    *out = v_null();
    Jv *j = arg_json(ctx, call, argv[0], &isnull);
    if (isnull) return true;
    if (!j) return false;
    if (argc > 1) {
        if (argv[1].type == VT_NULL) return true;
        if (!find_path(ctx, call, j, argv[1], &j)) return false;
        if (!j) return true;
    }
    const char *n = jv_type_name(j);
    *out = v_text(n, (uint32_t)strlen(n));
    return true;
}

static bool fn_json_extract(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    bool isnull;
    *out = v_null();
    if (argc < 2) return true;
    if (argc == 2 && argv[0].type == VT_TEXT && argv[1].type == VT_TEXT) {
        SkimStep step[SKIM_STEPS];
        if (skimmed(ctx, call, argv[0], step, json_skim_path(argv[1].u.s, argv[1].n, step), false, out)) return true;
    }
    Jv *j = arg_json(ctx, call, argv[0], &isnull);
    if (isnull) return true;
    if (!j) return false;
    if (argc == 2) {
        if (argv[1].type == VT_NULL) return true;
        Jv *v;
        if (!find_path(ctx, call, j, argv[1], &v)) return false;
        if (v) *out = sql_result(ctx, call, v);
        return true;
    }
    Jv *arr = jv_new(ctx->arena, JV_ARRAY);
    for (int i = 1; i < argc; i++) {
        if (argv[i].type == VT_NULL) return true;
        Jv *v;
        if (!find_path(ctx, call, j, argv[i], &v)) return false;
        jv_push(ctx->arena, arr, v ? v : jv_new(ctx->arena, JV_NULL));
    }
    *out = json_result(ctx, call, plain_json(ctx, call, arr));
    return true;
}

/* v, the value of `from`, into what a call puts together. */
static bool put(EvalCtx *ctx, const Expr *call, StrBuf *sb, Value v, const Expr *from) {
    const bool json = from->json_own || json_is_marked(v);
    if (json_put(sb, ctx->arena, v, json)) return true;
    if (json) json_mark(v.u.s);
    const Jv *j = value_json(ctx, call, v);
    if (j) jv_write(sb, j);
    return j != NULL;
}

/* The text in sb as a value. */
static Value put_result(EvalCtx *ctx, const Expr *call, const StrBuf *sb) {
    const Value r = v_text(arena_strndup(ctx->arena, sb->buf, sb->len), (uint32_t)sb->len);
    if (!call->json_own) json_mark(r.u.s);
    return r;
}

/* [a, b, …], or {a: b, …}. */
static bool put_all(EvalCtx *ctx, const Expr *call, int argc, const Value *argv, bool object, Value *out) {
    StrBuf *sb = json_scratch();
    sb_putc(sb, object ? '{' : '[');
    for (int i = 0; i < argc; i++) {
        if (i) sb_putc(sb, object && i % 2 ? ':' : ',');
        if (object && i % 2 == 0) json_put_text(sb, argv[i].u.s, argv[i].n);
        else if (!put(ctx, call, sb, argv[i], call->args[i])) return false;
    }
    sb_putc(sb, object ? '}' : ']');
    *out = put_result(ctx, call, sb);
    return true;
}

static bool fn_json_array(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    if (!binary(call)) return put_all(ctx, call, argc, argv, false, out);
    Jv *arr = jv_new(ctx->arena, JV_ARRAY);
    for (int i = 0; i < argc; i++) {
        Jv *e = value_json(ctx, call, argv[i]);
        if (!e) return false;
        jv_push(ctx->arena, arr, e);
    }
    *out = json_result(ctx, call, plain_json(ctx, call, arr));
    return true;
}

static bool fn_json_object(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    if (argc % 2) {
        db_error(ctx->err, "wrong_argument_count", call->off, "json_object() requires an even number of arguments");
        db_error_hint(ctx->err, "json_object(label, value, label, value, …)");
        return false;
    }
    for (int i = 0; i < argc; i += 2) {
        if (argv[i].type != VT_TEXT) {
            db_error(ctx->err, "syntax_error", call->off, "json_object() labels must be TEXT");
            db_error_hint(ctx->err, "give each label as a text value, e.g. json_object('a', 1)");
            return false;
        }
    }
    if (!binary(call)) return put_all(ctx, call, argc, argv, true, out);
    Jv *o = jv_new(ctx->arena, JV_OBJECT);
    for (int i = 0; i < argc; i += 2) {
        Jv *k = jv_from_sql(ctx->arena, argv[i], false);
        Jv *v = value_json(ctx, call, argv[i + 1]);
        if (!v) return false;
        jv_push(ctx->arena, o, k);
        jv_push(ctx->arena, o, v);
    }
    *out = json_result(ctx, call, plain_json(ctx, call, o));
    return true;
}

static bool fn_json_array_length(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    bool isnull;
    *out = v_null();
    Jv *j = arg_json(ctx, call, argv[0], &isnull);
    if (isnull) return true;
    if (!j) return false;
    if (argc > 1) {
        if (argv[1].type == VT_NULL) return true;
        if (!find_path(ctx, call, j, argv[1], &j)) return false;
        if (!j) return true;
    }
    *out = v_int(j->t == JV_ARRAY ? j->nk : 0);
    return true;
}

static bool edit_fn(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out, JvEdit how) {
    *out = v_null();
    if (argc == 0) return true;
    if (how != JV_EDIT_REMOVE && argc % 2 == 0) {
        db_error(ctx->err, "wrong_argument_count", call->off, "json%s() needs an odd number of arguments", call->name + (binary(call) ? 5 : 4));
        db_error_hint(ctx->err, "%s(json, path, value, path, value, …)", call->name);
        return false;
    }
    bool isnull;
    Jv *j = arg_json(ctx, call, argv[0], &isnull);
    if (isnull) return true;
    if (!j) return false;
    int step = how == JV_EDIT_REMOVE ? 1 : 2;
    for (int i = 1; i + step - 1 < argc; i += step) {
        if (argv[i].type == VT_NULL) {
            if (how == JV_EDIT_REMOVE) return true;
            continue;
        }
        Jv *val = NULL;
        if (how != JV_EDIT_REMOVE && !(val = value_json(ctx, call, argv[i + 1]))) return false;
        Value t = value_to_text(ctx->arena, argv[i]);
        const JvRc rc = jv_edit(ctx->arena, &j, t.u.s, t.n, how, val);
        if (rc == JV_PATHERR) return bad_path(ctx, call, t);
        if (rc == JV_NOARRAY) {
            db_error(ctx->err, "syntax_error", call->off, "not an array element: '%.*s'", (int)t.n, t.u.s);
            db_error_hint(ctx->err, "expected a path to a place in an array, e.g. '$.tags[0]', or '$.tags[#]' for its end");
            return false;
        }
        if (!j) return true; /* removed '$' */
    }
    *out = json_result(ctx, call, j);
    return true;
}

static bool fn_json_set(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    return edit_fn(ctx, call, argc, argv, out, JV_EDIT_SET);
}

static bool fn_json_insert(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    return edit_fn(ctx, call, argc, argv, out, JV_EDIT_INSERT);
}

static bool fn_json_replace(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    return edit_fn(ctx, call, argc, argv, out, JV_EDIT_REPLACE);
}

static bool fn_json_array_insert(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    return edit_fn(ctx, call, argc, argv, out, JV_EDIT_ARRAY);
}

static bool fn_json_remove(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    return edit_fn(ctx, call, argc, argv, out, JV_EDIT_REMOVE);
}

/* Two object keys equal (escapes compared by what they stand for). */
static bool same_key(Arena *a, const Jv *x, const Jv *y) {
    if (x->n == y->n && memcmp(x->s, y->s, x->n) == 0) return true;
    if (!memchr(x->s, '\\', x->n) && !memchr(y->s, '\\', y->n)) return false;
    Value u = jv_unescape(a, x->s, x->n), v = jv_unescape(a, y->s, y->n);
    return u.n == v.n && memcmp(u.u.s, v.u.s, u.n) == 0;
}

/* RFC 7396 merge patch of target by patch, as SQLite's json_patch: an
 * object patches key by key (null removes the first key of that name),
 * anything else replaces. */
static Jv *merge_patch(Arena *a, Jv *target, const Jv *patch) {
    if (patch->t != JV_OBJECT) return (Jv *)patch;
    if (!target || target->t != JV_OBJECT) target = jv_new(a, JV_OBJECT);
    for (uint32_t i = 0; i + 1 < patch->nk; i += 2) {
        const Jv *key = patch->kids[i], *val = patch->kids[i + 1];
        uint32_t at = UINT32_MAX;
        for (uint32_t j = 0; j + 1 < target->nk && at == UINT32_MAX; j += 2) {
            if (same_key(a, target->kids[j], key)) at = j;
        }
        if (val->t == JV_NULL) {
            if (at == UINT32_MAX) continue;
            memmove(target->kids + at, target->kids + at + 2, sizeof *target->kids * (target->nk - at - 2));
            target->nk -= 2;
        } else if (at == UINT32_MAX) {
            jv_push(a, target, (Jv *)key);
            jv_push(a, target, merge_patch(a, NULL, val));
        } else {
            target->kids[at + 1] = merge_patch(a, target->kids[at + 1], val);
        }
    }
    return target;
}

static bool fn_json_patch(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    (void)argc;
    bool n0, n1;
    Jv *target = arg_json(ctx, call, argv[0], &n0);
    if (n0) { /* (whatever the patch is) */
        *out = v_null();
        return true;
    }
    if (!target) return false;
    Jv *patch = arg_json(ctx, call, argv[1], &n1);
    if (n1) {
        *out = v_null();
        return true;
    }
    if (!patch) return false;
    *out = json_result(ctx, call, merge_patch(ctx->arena, target, patch));
    return true;
}

static void pretty(StrBuf *sb, const Jv *v, const char *ind, size_t indn, int depth) {
    if ((v->t != JV_ARRAY && v->t != JV_OBJECT) || v->nk == 0) {
        jv_write(sb, v);
        return;
    }
    const bool obj = v->t == JV_OBJECT;
    sb_putc(sb, obj ? '{' : '[');
    for (uint32_t i = 0; i < v->nk; i += obj ? 2 : 1) {
        sb_puts(sb, i ? ",\n" : "\n");
        for (int d = 0; d <= depth; d++) sb_append(sb, ind, indn);
        if (obj) {
            jv_write(sb, v->kids[i]);
            sb_puts(sb, ": ");
        }
        pretty(sb, v->kids[obj ? i + 1 : i], ind, indn, depth + 1);
    }
    sb_putc(sb, '\n');
    for (int d = 0; d < depth; d++) sb_append(sb, ind, indn);
    sb_putc(sb, obj ? '}' : ']');
}

/* json_pretty(json [, indent]): one element per line, each level indented
 * by indent (default four spaces), as SQLite. */
static bool fn_json_pretty(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    bool isnull;
    Jv *j = arg_json(ctx, call, argv[0], &isnull);
    if (isnull) {
        *out = v_null();
        return true;
    }
    if (!j) return false;
    Value ind = argc > 1 && argv[1].type != VT_NULL ? value_to_text(ctx->arena, argv[1]) : v_text("    ", 4);
    StrBuf sb;
    sb_init(&sb);
    pretty(&sb, j, ind.u.s, ind.n, 0);
    *out = v_text(arena_strndup(ctx->arena, sb.buf ? sb.buf : "", sb.len), (uint32_t)sb.len);
    sb_free(&sb);
    json_mark(out->u.s);
    return true;
}

static bool fn_json_quote(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    (void)argc;
    Jv *j = value_json(ctx, call, argv[0]);
    if (!j) return false;
    *out = json_result(ctx, call, j);
    return true;
}

/* The path that x -> t stands for: '$…' itself, '[2]' is '$[2]', a label
 * '$.label' (letters and digits) or '$."label"'. */
static Value arrow_path(Arena *a, Value t, bool *word) {
    *word = false;
    if (t.n == 0 || t.u.s[0] == '$') return t; /* ('': a bad path, as SQLite) */
    size_t i = 0;
    while (i < t.n && isalnum((unsigned char)t.u.s[i])) i++;
    *word = i == t.n;
    const bool index = t.n >= 3 && t.u.s[0] == '[' && t.u.s[t.n - 1] == ']';
    const char *before = *word ? "$." : index ? "$" : "$.\"", *after = *word || index ? "" : "\"";
    const size_t nb = strlen(before), na = strlen(after);
    char *p = arena_alloc_raw(a, nb + t.n + na + 1);
    memcpy(p, before, nb);
    memcpy(p + nb, t.u.s, t.n);
    memcpy(p + nb + t.n, after, na);
    return v_text(p, (uint32_t)(nb + t.n + na));
}

bool json_arrow(EvalCtx *ctx, const Expr *e, Value left, Value right, bool sql, Value *out) {
    *out = v_null();
    bool isnull;
    bool word = false;
    const Value given = right.type == VT_NULL || right.type == VT_INT ? right : value_to_text(ctx->arena, right);
    const Value path = given.type == VT_TEXT ? arrow_path(ctx->arena, given, &word) : v_null();
    if (left.type == VT_TEXT && ((right.type == VT_INT && right.u.i >= 0) || path.type == VT_TEXT)) {
        SkimStep step[SKIM_STEPS];
        step[0] = right.type == VT_INT ? (SkimStep){NULL, (size_t)right.u.i} : (SkimStep){given.u.s, given.n};
        if (skimmed(ctx, NULL, left, step, right.type == VT_INT || word ? 1 : json_skim_path(path.u.s, path.n, step), !sql, out)) return true;
    }
    Jv *j = arg_json(ctx, e, left, &isnull);
    if (isnull) return true;
    if (!j) return false;
    if (right.type == VT_NULL) return true;
    Jv *v = NULL;
    if (right.type == VT_INT) { /* an array index; negative counts from the end */
        if (j->t == JV_ARRAY) {
            int64_t ix = right.u.i < 0 ? (int64_t)j->nk + right.u.i : right.u.i;
            if (ix >= 0 && ix < (int64_t)j->nk) v = j->kids[ix];
        }
    } else {
        const JvRc rc = jv_find(j, path.u.s, path.n, &v);
        if (rc == JV_PATHERR) return bad_path(ctx, e, given);
        if (rc != JV_FOUND) v = NULL;
    }
    if (!v) return true;
    *out = sql ? jv_to_sql(ctx->arena, v) : json_result(ctx, NULL, v);
    return true;
}

/* ---- aggregates ---- */

bool json_agg_append(EvalCtx *ctx, const Expr *call, StrBuf *sb, bool object, Value v, Value val, int64_t count) {
    if (count > 1) sb_putc(sb, ',');
    if (object) {
        Value k = value_to_text(ctx->arena, v);
        if (k.type == VT_TEXT) k = value_to_nul(k);
        json_put_text(sb, k.type == VT_TEXT ? k.u.s : "", k.type == VT_TEXT ? k.n : 0);
        sb_putc(sb, ':');
        v = val;
    }
    return put(ctx, NULL, sb, v, call->args[object]);
}

Value json_agg_result(EvalCtx *ctx, const Expr *call, const char *body, size_t n, bool object) {
    char *s = arena_alloc_raw(ctx->arena, n + 3);
    s[0] = object ? '{' : '[';
    if (n) memcpy(s + 1, body, n);
    s[n + 1] = object ? '}' : ']';
    s[n + 2] = 0;
    const Jv *tree = binary(call) ? jv_parse(ctx->arena, s, n + 2, NULL) : NULL;
    if (tree) return jsonb_result(ctx, tree);
    if (!call->json_own) json_mark(s);
    return v_text(s, (uint32_t)(n + 2));
}

const FuncDef json_functions[] = {
    {"json", 1, 1, fn_json, false},
    {"json_valid", 1, 2, fn_json_valid, false},
    {"json_error_position", 1, 1, fn_json_error_position, false},
    {"json_type", 1, 2, fn_json_type, false},
    {"json_extract", 1, -1, fn_json_extract, false},
    {"json_array", 0, -1, fn_json_array, false},
    {"json_object", 0, -1, fn_json_object, false},
    {"json_array_length", 1, 2, fn_json_array_length, false},
    {"json_set", 1, -1, fn_json_set, false},
    {"json_insert", 1, -1, fn_json_insert, false},
    {"json_replace", 1, -1, fn_json_replace, false},
    {"json_remove", 1, -1, fn_json_remove, false},
    {"json_array_insert", 0, -1, fn_json_array_insert, false},
    {"json_quote", 1, 1, fn_json_quote, false},
    {"json_patch", 2, 2, fn_json_patch, false},
    {"json_pretty", 1, 2, fn_json_pretty, false},
    {"jsonb", 1, 1, fn_json, false},
    {"jsonb_extract", 1, -1, fn_json_extract, false},
    {"jsonb_array", 0, -1, fn_json_array, false},
    {"jsonb_object", 0, -1, fn_json_object, false},
    {"jsonb_set", 1, -1, fn_json_set, false},
    {"jsonb_insert", 1, -1, fn_json_insert, false},
    {"jsonb_replace", 1, -1, fn_json_replace, false},
    {"jsonb_remove", 1, -1, fn_json_remove, false},
    {"jsonb_patch", 2, 2, fn_json_patch, false},
    {"jsonb_array_insert", 0, -1, fn_json_array_insert, false},
};
const size_t n_json_functions = sizeof json_functions / sizeof json_functions[0];
