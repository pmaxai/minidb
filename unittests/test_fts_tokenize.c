/* Keyword search tokenizers. Without arguments: fixed checks. With
 * tokenizer words as arguments (e.g. "unicode61 remove_diacritics 2"):
 * prints the tokens of each stdin line as a JSON array of strings (used
 * by tools/fts_tokdiff.py to compare with SQLite's FTS5). */
#include "fts_tokenize.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures = 0;
#define CHECK(cond) \
    do { \
        if (!(cond)) { \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
            failures++; \
        } \
    } while (0)

typedef struct Out {
    char text[1024];
    size_t n;
    size_t count;
    size_t start[64], end[64];
} Out;

static int collect(void *ctx, const char *tok, size_t len, size_t start, size_t end) {
    Out *o = ctx;
    if (o->n + len + 2 >= sizeof o->text) return 1;
    if (o->count) o->text[o->n++] = '|';
    memcpy(o->text + o->n, tok, len);
    o->n += len;
    o->text[o->n] = 0;
    if (o->count < 64) o->start[o->count] = start, o->end[o->count] = end;
    o->count++;
    return 0;
}

static FtsTokenizer *make(const char *spec) {
    char buf[256];
    const char *argv[16];
    int argc = 0;
    snprintf(buf, sizeof buf, "%s", spec);
    for (char *p = strtok(buf, " "); p && argc < 16; p = strtok(NULL, " ")) argv[argc++] = p;
    int unknown;
    char err[200];
    FtsTokenizer *t = fts_tokenizer_new(argv, argc, &unknown, err, sizeof err);
    if (!t) fprintf(stderr, "%s: %s\n", spec, err);
    return t;
}

static const char *toks(const char *spec, const char *text, Out *o) {
    memset(o, 0, sizeof *o);
    FtsTokenizer *t = make(spec);
    if (!t) return "<error>";
    fts_tokenize(t, text, strlen(text), o, collect);
    fts_tokenizer_free(t);
    return o->text;
}

static void test_fixed(void) {
    Out o;
    CHECK(!strcmp(toks("unicode61", "Hello, World! foo_bar 42x", &o), "hello|world|foo|bar|42x"));
    CHECK(o.start[1] == 7 && o.end[1] == 12);
    CHECK(!strcmp(toks("unicode61", "Caf\xc3\xa9 \xc3\x89T\xc3\x89", &o), "cafe|ete"));
    CHECK(o.end[0] == 5 && o.start[1] == 6 && o.end[1] == 11);
    CHECK(!strcmp(toks("unicode61 remove_diacritics 0", "Caf\xc3\xa9", &o), "caf\xc3\xa9"));
    /* U+01D6 (u with diaeresis and macron): only remove_diacritics 2 */
    CHECK(!strcmp(toks("unicode61", "\xc7\x96", &o), "\xc7\x96"));
    CHECK(!strcmp(toks("unicode61 remove_diacritics 2", "\xc7\x96", &o), "u"));
    /* e + combining acute continues the token; the accent is dropped
     * unless remove_diacritics is 0 */
    CHECK(!strcmp(toks("unicode61", "e\xcc\x81t\xc3\xa9", &o), "ete"));
    CHECK(!strcmp(toks("unicode61 remove_diacritics 0", "e\xcc\x81t", &o), "e\xcc\x81t"));
    CHECK(!strcmp(toks("unicode61 tokenchars _", "foo_bar baz", &o), "foo_bar|baz"));
    CHECK(!strcmp(toks("unicode61 separators x", "axb", &o), "a|b"));
    /* Greek final sigma folds to sigma; CJK is one token without spaces */
    CHECK(!strcmp(toks("unicode61", "\xce\xa3\xcf\x82 \xe4\xb8\xad\xe6\x96\x87", &o),
                  "\xcf\x83\xcf\x83|\xe4\xb8\xad\xe6\x96\x87"));
    CHECK(!strcmp(toks("trigram", "AbCd", &o), "abc|bcd"));
    CHECK(o.start[0] == 0 && o.end[0] == 3 && o.start[1] == 1 && o.end[1] == 4);
    CHECK(!strcmp(toks("trigram case_sensitive 1", "AbCd", &o), "AbC|bCd"));
    CHECK(!strcmp(toks("trigram", "ab", &o), "") && o.count == 0);
    CHECK(!strcmp(toks("trigram remove_diacritics 1", "\xc3\xa9t\xc3\xa9", &o), "ete"));
    CHECK(!strcmp(toks("trigram", "\xc3\xa9t\xc3\xa9!", &o), "\xc3\xa9t\xc3\xa9|t\xc3\xa9!"));
    CHECK(o.end[0] == 5 && o.start[1] == 2 && o.end[1] == 6);
    int unknown;
    char err[200];
    const char *bad[] = {"porter"};
    CHECK(!fts_tokenizer_new(bad, 1, &unknown, err, sizeof err) && unknown == 1);
    const char *badopt[] = {"unicode61", "remove_diacritics", "3"};
    CHECK(!fts_tokenizer_new(badopt, 3, &unknown, err, sizeof err) && unknown == 0);
    const char *odd[] = {"trigram", "case_sensitive"};
    CHECK(!fts_tokenizer_new(odd, 2, &unknown, err, sizeof err) && unknown == 0);
    const char *conflict[] = {"trigram", "case_sensitive", "1", "remove_diacritics", "1"};
    CHECK(!fts_tokenizer_new(conflict, 5, &unknown, err, sizeof err));
}

static int print_tok(void *ctx, const char *tok, size_t len, size_t start, size_t end) {
    int *first = ctx;
    (void)start, (void)end;
    printf("%s\"", *first ? "" : ", ");
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)tok[i];
        if (c == '"' || c == '\\') printf("\\%c", c);
        else if (c < 0x20) printf("\\u%04x", c);
        else putchar(c);
    }
    putchar('"');
    *first = 0;
    return 0;
}

static int dump(int argc, char **argv) {
    int unknown;
    char err[200];
    FtsTokenizer *t = fts_tokenizer_new((const char *const *)argv, argc, &unknown, err, sizeof err);
    if (!t) {
        fprintf(stderr, "%s\n", err);
        return 1;
    }
    char *line = NULL;
    size_t cap = 0;
    ssize_t n;
    while ((n = getline(&line, &cap, stdin)) > 0) {
        if (line[n - 1] == '\n') n--;
        int first = 1;
        putchar('[');
        fts_tokenize(t, line, (size_t)n, &first, print_tok);
        puts("]");
    }
    free(line);
    fts_tokenizer_free(t);
    return 0;
}

int main(int argc, char **argv) {
    if (argc > 1) return dump(argc - 1, argv + 1);
    test_fixed();
    if (failures) fprintf(stderr, "%d failures\n", failures);
    return failures ? 1 : 0;
}
