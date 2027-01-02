#include "rowflags.h"

#include <stdio.h>
#include <stdlib.h>

#include "util.h"

enum { SLOTS = sizeof ((RowFlags *)0)->f / sizeof ((RowFlags *)0)->f[0] };

bool *flags_take(RowFlags *rf, size_t n) {
    int at = -1;
    for (int i = 0; i < SLOTS; i++) {
        if (rf->out[i]) continue;
        at = i;
        if (rf->cap[i] >= n) break;
    }
    if (at < 0) {
        fprintf(stderr, "minidb: more than %d arrays of row flags\n", (int)SLOTS);
        abort();
    }
    if (rf->cap[at] < n) {
        free(rf->f[at]);
        rf->cap[at] = n + n / 8 + 64;
        rf->f[at] = xcalloc(rf->cap[at], 1); /* (large: pages of zeros that cost nothing until they are touched) */
    }
    rf->out[at] = true;
    return rf->f[at];
}

void flags_unset(bool *f, const size_t *rows, size_t n) {
    for (size_t i = 0; i < n; i++) f[rows[i]] = false;
}

void flags_give(RowFlags *rf, const bool *f) {
    for (int i = 0; i < SLOTS; i++) {
        if (rf->f[i] == f) rf->out[i] = false;
    }
}

static void drop(RowFlags *rf, int i) {
    free(rf->f[i]);
    rf->f[i] = NULL;
    rf->cap[i] = 0;
    rf->out[i] = false;
}

void flags_drop(RowFlags *rf, const bool *f) {
    for (int i = 0; i < SLOTS && f; i++) {
        if (rf->out[i] && rf->f[i] == f) drop(rf, i);
    }
}

void flags_end(RowFlags *rf) {
    for (int i = 0; i < SLOTS; i++) {
        if (rf->out[i]) drop(rf, i);
    }
}

void flags_free(RowFlags *rf) {
    for (int i = 0; i < SLOTS; i++) rf->out[i] = true;
    flags_end(rf);
}
