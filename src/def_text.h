/* The texts that define a table, its CHECKs, generated columns and indexes,
 * and the names in them, which ALTER TABLE … RENAME changes as SQLite does. */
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

#endif
