/* The texts that define a table: CREATE TABLE (table_text.c), its CHECKs,
 * generated columns and indexes, and the names in them, which ALTER TABLE …
 * RENAME changes as SQLite does. */
#ifndef MINIDB_DEF_TEXT_H
#define MINIDB_DEF_TEXT_H

#include "exec_int.h"

/* A name in a text: n bytes from at. */
typedef struct NamePlace {
    uint32_t at, n;
    bool quoted;
} NamePlace;
typedef VEC(NamePlace) NamePlaces;

/* The token at `at`. */
NamePlace name_place(const char *text, uint32_t at);
/* Adds where column name stands in the expression text[from, to) or, with
 * table, where the table name qualifies a column (name.x). */
void expr_names(const char *text, uint32_t from, uint32_t to, const char *name, bool table, NamePlaces *out);
/* text with another name at the places (malloc'd; the list is freed). */
char *text_renamed(const char *text, NamePlaces *places, const NewName *to);

/* An expression's text, or a CREATE INDEX's, after the column (or, with
 * table, the table) old is called something else; malloc'd. */
char *expr_text_renamed(const char *text, const char *old, bool table, const NewName *to);
char *index_text_renamed(const char *text, const char *old, bool table, const NewName *to);

/* ---- CREATE TABLE as written (Table.sql), for sqlite_schema ----
 * ALTER TABLE changes the text where SQLite does. A text that then would
 * not say what the table is, or a table from before texts were kept, has
 * none: one is written from the catalog (schema_table_sql). */

/* Keeps c's text (src: the statement's source) for the new table t. */
void table_text_keep(Table *t, const char *src, const CreateTable *c);
/* The text SQLite gives a CREATE TABLE … AS. */
void table_text_of_query(Table *t);
/* sql, a CREATE TABLE, parsed into the statement's arena; NULL with the error. */
const CreateTable *table_text_parsed(Db *db, const char *sql, DbError *err);
/* The table that text c makes, without rows; NULL with the error. */
Table *table_of_text(const CreateTable *c, DbError *err);
/* t's text is now `fresh` (malloc'd, taken over), if it says what t is. */
void table_text_set(Db *db, Table *t, char *fresh);
/* After ADD COLUMN: def, as written, comes after the last column. */
void table_text_added(Db *db, Table *t, const char *def, uint32_t n);
/* After DROP COLUMN of column number col. */
void table_text_dropped(Db *db, Table *t, int col);
/* After column `old` of t (or, with table, t itself, once called old) was
 * renamed: in t's text and in those that refer to t. */
void table_texts_renamed(Db *db, const Table *t, const char *old, bool table, const NewName *to);

#endif
