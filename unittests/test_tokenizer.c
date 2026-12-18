/* Unicode tables and the WordPiece tokenizer on the real model files.
 * Without arguments: fixed checks. With a model folder as argument: prints
 * the ids of each stdin line as a JSON array (used by tools/tokdiff.py). */
#include "tokenizer.h"
#include "unicode.h"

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

static void test_unicode(void) {
    uint32_t o[4];
    CHECK(uc_class('a') == UC_ELSE && uc_class(',') == UC_PUNCT && uc_class('$') == UC_ELSE);
    CHECK(uc_class(0x0301) == UC_MN && uc_class(0x3001) == UC_PUNCT && uc_class(0x00A0) == UC_ZS);
    CHECK(uc_class(0x200B) == UC_OTHER && uc_class(0xE000) == UC_OTHER && uc_class(0x10FFFF) == UC_OTHER);
    CHECK(uc_decompose(0x00E9, o) == 2 && o[0] == 'e' && o[1] == 0x0301);
    CHECK(uc_decompose(0x1EC7, o) == 3 && o[0] == 'e' && o[1] == 0x0323 && o[2] == 0x0302);
    CHECK(uc_decompose(0xD4DB, o) == 3 && o[0] == 0x1111 && o[1] == 0x1171 && o[2] == 0x11B6);
    CHECK(uc_lower_full('Q', o) == 1 && o[0] == 'q');
    CHECK(uc_lower_full(0x0130, o) == 2 && o[0] == 'i' && o[1] == 0x0307);
    CHECK(uc_lower_full(0x0391, o) == 1 && o[0] == 0x03B1);
    CHECK(uc_lower_full(0x1E9E, o) == 1 && o[0] == 0x00DF);
    char b[4];
    CHECK(utf8_put(b, 0x1F600) == 4 && (unsigned char)b[0] == 0xF0);
}

static size_t enc(const Tokenizer *t, const char *s, int32_t *out, size_t max) {
    IdVec ids = {0};
    tokenizer_encode(t, s, strlen(s), &ids, 0);
    size_t n = ids.len;
    for (size_t i = 0; i < n && i < max; i++) out[i] = ids.items[i];
    vec_free(&ids);
    return n;
}

static void test_minilm(void) {
    char err[256];
    Tokenizer *t = tokenizer_load("models/minilm", err, sizeof err);
    if (!t) {
        fprintf(stderr, "skipping tokenizer checks: %s\n", err);
        return;
    }
    int32_t ids[16];
    CHECK(tokenizer_id(t, "[CLS]") == 101 && tokenizer_id(t, "[SEP]") == 102 && tokenizer_unk(t) == 100);
    CHECK(enc(t, "hello world", ids, 16) == 2 && ids[0] == 7592 && ids[1] == 2088);
    CHECK(enc(t, "Hello, World!", ids, 16) == 4 && ids[0] == 7592 && ids[1] == 1010 && ids[3] == 999);
    CHECK(enc(t, "H\xc3\xa9llo", ids, 16) == 1 && ids[0] == 7592);
    CHECK(enc(t, "  \t\n ", ids, 16) == 0);
    CHECK(enc(t, "unaffable", ids, 16) == 3 && ids[0] == tokenizer_id(t, "una"));
    IdVec v = {0};
    tokenizer_encode(t, "a b c d e", 9, &v, 3);
    CHECK(v.len == 3);
    vec_free(&v);
    /* random bytes (invalid UTF-8, controls, long words): no crash, ids valid */
    unsigned seed = 12345;
    char buf[700];
    for (int round = 0; round < 300; round++) {
        size_t n = (size_t)(round * 7 % 700);
        for (size_t i = 0; i < n; i++) {
            seed = seed * 1103515245u + 12345u;
            buf[i] = (char)(seed >> 16);
        }
        IdVec r = {0};
        tokenizer_encode(t, buf, n, &r, round % 5 ? 0 : 7);
        for (size_t i = 0; i < r.len; i++) CHECK(r.items[i] >= 0 && (size_t)r.items[i] < tokenizer_vocab_size(t));
        vec_free(&r);
    }
    tokenizer_free(t);
    CHECK(tokenizer_load("/nonexistent", err, sizeof err) == NULL);
}

static void dump(const char *dir) {
    char err[256];
    Tokenizer *t = tokenizer_load(dir, err, sizeof err);
    if (!t) {
        fprintf(stderr, "%s\n", err);
        exit(1);
    }
    static char line[1 << 16];
    while (fgets(line, sizeof line, stdin)) {
        size_t n = strlen(line);
        if (n && line[n - 1] == '\n') line[--n] = 0;
        IdVec ids = {0};
        tokenizer_encode(t, line, n, &ids, 0);
        printf("[");
        for (size_t i = 0; i < ids.len; i++) printf(i ? ", %d" : "%d", ids.items[i]);
        printf("]\n");
        vec_free(&ids);
    }
    tokenizer_free(t);
}

int main(int argc, char **argv) {
    if (argc > 1) {
        dump(argv[1]);
        return 0;
    }
    test_unicode();
    test_minilm();
    return failures ? 1 : 0;
}
