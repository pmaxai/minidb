/* JSON values for the SQL JSON functions (SPEC stage 13; SQLite's json1
 * on text, reference/sqlite-doc/json1.html): a tree parsed from JSON text
 * (JSON5 extensions accepted, as SQLite does), written back minified in
 * canonical JSON, paths ($.a.b[2], $[#-1], $."x.y"), lookups and edits.
 * Strings and numbers keep their canonical JSON text (escapes as
 * written), so json() returns them as given.
 *
 * Ownership: every node and text lives in the arena passed in. */
#ifndef MINIDB_JSONV_H
#define MINIDB_JSONV_H

#include "arena.h"
#include "strbuf.h"
#include "value.h"

#include <stdbool.h>
#include <stdint.h>

typedef enum { JV_NULL, JV_TRUE, JV_FALSE, JV_INT, JV_REAL, JV_TEXT, JV_ARRAY, JV_OBJECT } JvType;

typedef struct Jv Jv;
struct Jv {
    JvType t;
    const char *s; /* INT/REAL: canonical number; TEXT: JSON-escaped content without quotes */
    uint32_t n;
    uint32_t raw_n; /* bytes as written in the input (SQLite's binary JSON keeps those; id offsets) */
    const char *raw; /* INT/REAL/TEXT written in a JSON5 form: that form; NULL: s */
    Jv **kids;     /* ARRAY: elements; OBJECT: key, value, key, value, … (keys are TEXT) */
    uint32_t nk, cap;
};

/* Parses JSON text (JSON5 accepted); NULL if malformed. *json5 (if
 * given) tells whether a JSON5-only form was used. */
Jv *jv_parse(Arena *a, const char *s, size_t n, bool *json5);
/* Where the text stops being JSON, as the number of a character from 1 on;
 * 0 if it is JSON. */
size_t jv_error(Arena *a, const char *s, size_t n);
/* Minified canonical JSON. */
void jv_write(StrBuf *sb, const Jv *v);
/* The SQL value json_extract gives: NULL, 1/0, integer, real, unescaped
 * text, or the JSON text of an array/object. */
Value jv_to_sql(Arena *a, const Jv *v);
/* json_type's name. */
const char *jv_type_name(const Jv *v);
/* An SQL value as JSON (numbers as SQLite prints them in JSON, text as a
 * string; is_json: the text is JSON already). NULL for a blob. */
Jv *jv_from_sql(Arena *a, Value v, bool is_json);
/* SQL text → a JSON string's escaped content. */
void jv_escape(StrBuf *sb, const char *s, size_t n);
/* The text of a TEXT node unescaped (UTF-8). */
Value jv_unescape(Arena *a, const char *s, size_t n);

Jv *jv_new(Arena *a, JvType t);
void jv_push(Arena *a, Jv *container, Jv *kid);

typedef enum { JV_FOUND, JV_NOTFOUND, JV_PATHERR, JV_NOARRAY } JvRc; /* NOARRAY: JV_EDIT_ARRAY at no element of an array */

/* The node at a path ("$", "$.a.b[2]", "$.\"x.y\"", "$[#-1]"), parsed
 * while walking: a malformed step is JV_PATHERR only when reached. */
JvRc jv_find(Jv *root, const char *path, size_t n, Jv **out);
/* The member `key` of an object, or NULL. */
Jv *jv_get_key(Jv *obj, const char *key, size_t klen);

/* JV_EDIT_ARRAY: before the element of an array (json_array_insert). */
typedef enum { JV_EDIT_SET, JV_EDIT_INSERT, JV_EDIT_REPLACE, JV_EDIT_REMOVE, JV_EDIT_ARRAY } JvEdit;
/* Applies one edit; *root may be replaced (set/replace of '$') or become
 * NULL (remove of '$'). set/insert create missing members (and the
 * containers on the way; an array grows only at its end). */
JvRc jv_edit(Arena *a, Jv **root, const char *path, size_t n, JvEdit how, Jv *val);

/* json_each / json_tree rows: one call per row (texts valid during the
 * call). key: NULL (the top), an array index, or an object key; id and
 * parent (−1 = NULL) are offsets in SQLite's binary JSON. */
typedef void (*JvRowFn)(void *ud, const Jv *v, Value key, int64_t id, int64_t parent, const char *fullkey,
                        size_t fklen, const char *path, size_t plen);
/* json_each's rows for the children of v, an array or object at the path
 * (path is its text), without ids (0), and without their paths if !paths. */
void jv_each(Arena *a, const Jv *v, const char *path, size_t n, bool paths, JvRowFn fn, void *ud);
/* json_each (tree = false: the children of the node at the path, or the
 * node itself if it is no container) or json_tree (the node and all
 * below it). */
JvRc jv_walk(Arena *a, Jv *root, const char *path, size_t n, bool tree, JvRowFn fn, void *ud);

/* ---- SQLite's binary JSON (jsonb.c) ---- */

/* v as JSONB. */
void jsonb_write(StrBuf *sb, const Jv *v);
/* Does the blob look like JSONB (its first element fills it)? */
bool jsonb_looks(const void *p, size_t n);
/* The tree, or NULL if something in it is not JSONB. */
Jv *jsonb_read(Arena *a, const void *p, size_t n);
/* 0: JSONB through and through, else where (from 1 on) it stops being that. */
size_t jsonb_error(Arena *a, const void *p, size_t n);

#endif
