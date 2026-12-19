/* FTS5 query parser: trees for queries whose matches were checked
 * against SQLite (precedence, implicit AND, errors). */
#include "fts_query.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures = 0;

static void check(Table *t, const char *q, const char *want) {
    Arena a;
    arena_init(&a, 4096);
    DbError err = {0};
    char got[512];
    FqNode *n = fts_query_parse(&a, q, strlen(q), t, 0, &err);
    if (n) fts_query_dump(n, t, got, sizeof got);
    else snprintf(got, sizeof got, "ERR %s", err.code);
    if (strcmp(got, want) != 0) {
        fprintf(stderr, "query %s: got %s, want %s (%s)\n", q, got, want, err.message);
        failures++;
    }
    arena_free(&a);
}

int main(void) {
    Table *t = table_new("t");
    table_add_column(t, "x", "");
    table_add_column(t, "y", "");
    FtsTable *f = calloc(1, sizeof(FtsTable));
    const char *argv[] = {"unicode61"};
    int unknown = 0;
    char msg[64];
    f->tok = fts_tokenizer_new(argv, 1, &unknown, msg, sizeof msg);
    t->fts = f;
    check(t, "a OR b c", "(OR \"a\" (AND \"b\" \"c\"))");
    check(t, "a b OR c", "(OR (AND \"a\" \"b\") \"c\")");
    check(t, "a NOT b c", "(NOT \"a\" (AND \"b\" \"c\"))");
    check(t, "a NOT b OR c", "(OR (NOT \"a\" \"b\") \"c\")");
    check(t, "a OR b NOT c", "(OR \"a\" (NOT \"b\" \"c\"))");
    check(t, "a NOT b AND c", "(AND (NOT \"a\" \"b\") \"c\")");
    check(t, "a NOT b NOT c", "(NOT (NOT \"a\" \"b\") \"c\")");
    check(t, "a b NOT c OR b", "(OR (NOT (AND \"a\" \"b\") \"c\") \"b\")");
    check(t, "a and b", "(AND (AND \"a\" \"and\") \"b\")");
    check(t, "\"a b\"", "\"a b\"");
    check(t, "a + b", "\"a b\"");
    check(t, "a*", "\"a*\"");
    check(t, "b*c", "(AND \"b*\" \"c\")");
    check(t, "x:a", "{x}\"a\"");
    check(t, "{x y}:a", "{x y}\"a\"");
    check(t, "-x:a", "{y}\"a\"");
    check(t, "X : a b", "(AND {x}\"a\" \"b\")");
    check(t, "x:(a OR y:b)", "(OR {x}\"a\" {}\"b\")");
    check(t, "^a", "^\"a\"");
    check(t, "NEAR(a b)", "NEAR(\"a\" \"b\", 10)");
    check(t, "NEAR(a b, 2)", "NEAR(\"a\" \"b\", 2)");
    check(t, "near a", "(AND \"near\" \"a\")");
    check(t, "\"\"", "\"\"");
    check(t, "Hello \"Wörld \"\"Wide\"\"\"*", "(AND \"hello\" \"world wide*\")");
    check(t, "(a OR b) AND c", "(AND (OR \"a\" \"b\") \"c\")");
    check(t, "\"\" a", "\"a\"");
    check(t, "a \"\" b", "(AND \"a\" \"b\")");
    check(t, "\"\" \"\"", "\"\"");
    check(t, "a OR \"\"", "(OR \"a\" \"\")");
    check(t, "NEAR(\"\" a \"\")", "NEAR(\"a\", 10)");
    check(t, "(a) b", "ERR syntax_error");
    check(t, "a (b OR c)", "ERR syntax_error");
    check(t, "a OR (b) c", "ERR syntax_error");
    check(t, "NOT a", "ERR syntax_error");
    check(t, "a NOT", "ERR syntax_error");
    check(t, "a OR", "ERR syntax_error");
    check(t, "(a", "ERR syntax_error");
    check(t, "a)", "ERR syntax_error");
    check(t, "a'b", "ERR syntax_error");
    check(t, "a.b", "ERR syntax_error");
    check(t, "\"a", "ERR syntax_error");
    check(t, "NEAR(a b, x)", "ERR syntax_error");
    check(t, "", "ERR syntax_error");
    check(t, "z:b", "ERR no_such_column");
    char deep[4000];
    memset(deep, '(', 1000);
    strcpy(deep + 1000, "a");
    check(t, deep, "ERR too_complex");
    table_free(t);
    if (failures) fprintf(stderr, "%d failures\n", failures);
    if (failures) return 1;
    return 0;
}
