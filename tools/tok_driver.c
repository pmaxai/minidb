/* Tokenizer driver for tools/tokdiff.py: reads one text per line from
 * stdin and prints its WordPiece ids (no special tokens) as a JSON array
 * per line. Built by tokdiff.py into build/tok_driver.
 *   tok_driver MODEL_DIR < texts */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "tokenizer.h"

int main(int argc, char **argv) {
    if (argc != 2) {
        fprintf(stderr, "usage: tok_driver MODEL_DIR < texts\n");
        return 2;
    }
    char err[256];
    Tokenizer *t = tokenizer_load(argv[1], err, sizeof err);
    if (!t) {
        fprintf(stderr, "%s\n", err);
        return 1;
    }
    char *line = NULL;
    size_t cap = 0;
    ssize_t n;
    while ((n = getline(&line, &cap, stdin)) >= 0) {
        if (n > 0 && line[n - 1] == '\n') n--;
        IdVec ids = {0};
        tokenizer_encode(t, line, (size_t)n, &ids, 0);
        putchar('[');
        for (size_t i = 0; i < ids.len; i++) printf(i ? ", %d" : "%d", (int)ids.items[i]);
        puts("]");
        vec_free(&ids);
    }
    free(line);
    tokenizer_free(t);
    return 0;
}
