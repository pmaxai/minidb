/* Keyword search tokenizers (see fts_tokenize.h). The behaviour follows
 * SQLite's FTS5 documentation: unicode61 token characters are the general
 * categories L*, N* and Co (changed by tokenchars/separators), combining
 * marks U+0300..U+0331 continue a token, text is case folded and, with
 * remove_diacritics 1 (default) or 2, accented Latin letters lose their
 * accents; trigram emits every run of three characters with the byte range
 * up to the next character. */
#include "fts_tokenize.h"

#include "textutil.h"
#include "unicode.h"

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

typedef struct FtsKind FtsKind;

struct FtsTokenizer {
    const FtsKind *kind;
    int remove_diacritics; /* unicode61: 0..2; trigram: 0 or 2 */
    bool fold;             /* trigram: case-insensitive */
    uint8_t ascii[128];    /* unicode61: 1 = ASCII token character */
    uint32_t *exc;         /* unicode61: non-ASCII code points whose token status is flipped (sorted) */
    size_t nexc;
};

struct FtsKind {
    const char *name;
    bool (*configure)(FtsTokenizer *t, const char *const *opts, int n, char *err, size_t errlen);
    int (*tokenize)(const FtsTokenizer *t, const char *text, size_t len, void *ctx, FtsTokenFn fn);
};

/* ---- character data ---- */

static bool in_ranges(uint32_t c) {
    size_t lo = 0, hi = fts_token_range_count;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (c < fts_token_ranges[mid].lo) hi = mid;
        else if (c > fts_token_ranges[mid].hi) lo = mid + 1;
        else return true;
    }
    return false;
}

static bool is_diacritic(uint32_t c) {
    if (c < 768 || c > 817) return false;
    return c < 800 ? (fts_dia_mask[0] >> (c - 768)) & 1 : (fts_dia_mask[1] >> (c - 800)) & 1;
}

static uint32_t remove_diacritic(uint32_t c, bool complex) {
    size_t lo = 0, hi = fts_dia_count;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (c < fts_dia[mid].cp) hi = mid;
        else if (c > fts_dia[mid].cp) lo = mid + 1;
        else return (fts_dia[mid].complex && !complex) ? c : (uint32_t)(unsigned char)fts_dia[mid].letter;
    }
    return c;
}

uint32_t fts_fold(uint32_t c, int rd) {
    if (c < 128) return (c >= 'A' && c <= 'Z') ? c + 32 : c;
    if (c < 65536) {
        size_t lo = 0, hi = fts_fold_map_count;
        while (lo < hi) {
            size_t mid = (lo + hi) / 2;
            if (c < fts_fold_map[mid].from) hi = mid;
            else if (c > fts_fold_map[mid].from) lo = mid + 1;
            else {
                c = fts_fold_map[mid].to;
                break;
            }
        }
        if (!rd) return c;
        /* a combining accent inside a token disappears with the accents */
        return is_diacritic(c) ? 0 : remove_diacritic(c, rd == 2);
    }
    if (c >= 66560 && c < 66600) return c + 40; /* Deseret */
    return c;
}

/* ---- token buffer: a stack block, on the heap once a token outgrows it ---- */

typedef struct TokBuf {
    char *p;
    size_t len, cap;
    char stack[256];
} TokBuf;

static void tb_init(TokBuf *b) {
    b->p = b->stack;
    b->len = 0;
    b->cap = sizeof b->stack;
}

static bool tb_put(TokBuf *b, uint32_t cp) {
    if (cp < 128 && b->len < b->cap) { /* ASCII fast path */
        b->p[b->len++] = (char)cp;
        return true;
    }
    if (b->len + 4 > b->cap) {
        size_t cap = b->cap * 2;
        char *np = b->p == b->stack ? malloc(cap) : realloc(b->p, cap);
        if (!np) return false;
        if (b->p == b->stack) memcpy(np, b->stack, b->len);
        b->p = np;
        b->cap = cap;
    }
    b->len += (size_t)utf8_put(b->p + b->len, cp);
    return true;
}

static void tb_free(TokBuf *b) {
    if (b->p != b->stack) free(b->p);
}

/* ---- unicode61 ---- */

static bool u61_is_token(const FtsTokenizer *t, uint32_t c) {
    if (c < 128) return t->ascii[c];
    bool flip = false;
    size_t lo = 0, hi = t->nexc;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (c < t->exc[mid]) hi = mid;
        else if (c > t->exc[mid]) lo = mid + 1;
        else {
            flip = true;
            break;
        }
    }
    return in_ranges(c) != flip;
}

/* tokenchars (want = true) or separators (want = false). */
static bool u61_set_chars(FtsTokenizer *t, const char *s, bool want) {
    size_t n = strlen(s);
    for (size_t i = 0; i < n;) {
        uint32_t c = utf8_next(s, n, &i);
        if (c < 128) {
            t->ascii[c] = want;
            continue;
        }
        if (is_diacritic(c) || u61_is_token(t, c) == want) continue;
        uint32_t *ne = realloc(t->exc, (t->nexc + 1) * sizeof *ne);
        if (!ne) return false;
        t->exc = ne;
        size_t k = t->nexc;
        while (k > 0 && t->exc[k - 1] > c) {
            t->exc[k] = t->exc[k - 1];
            k--;
        }
        t->exc[k] = c;
        t->nexc++;
    }
    return true;
}

static bool u61_configure(FtsTokenizer *t, const char *const *opts, int n, char *err, size_t errlen) {
    t->remove_diacritics = 1;
    for (int c = 0; c < 128; c++)
        t->ascii[c] = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
    for (int i = 0; i + 1 < n; i += 2) {
        const char *k = opts[i], *v = opts[i + 1];
        if (!strcasecmp(k, "remove_diacritics")) {
            if (!(v[0] >= '0' && v[0] <= '2') || v[1]) {
                snprintf(err, errlen, "remove_diacritics must be 0, 1 or 2, found '%s'", v);
                return false;
            }
            t->remove_diacritics = v[0] - '0';
        } else if (!strcasecmp(k, "tokenchars") || !strcasecmp(k, "separators")) {
            if (!u61_set_chars(t, v, !strcasecmp(k, "tokenchars"))) {
                snprintf(err, errlen, "out of memory");
                return false;
            }
        } else {
            snprintf(err, errlen, "unknown unicode61 option '%s' (options: remove_diacritics, tokenchars, separators)", k);
            return false;
        }
    }
    return true;
}

/* utf8_next with ASCII bytes decoded inline (most text is ASCII). */
static inline uint32_t next_cp(const char *s, size_t len, size_t *i) {
    unsigned char b = (unsigned char)s[*i];
    if (b < 128) {
        (*i)++;
        return b;
    }
    return utf8_next(s, len, i);
}

static int u61_tokenize(const FtsTokenizer *t, const char *text, size_t len, void *ctx, FtsTokenFn fn) {
    TokBuf b;
    tb_init(&b);
    int rc = 0;
    for (size_t i = 0; i < len && rc == 0;) {
        size_t start = i;
        uint32_t c = next_cp(text, len, &i);
        if (!u61_is_token(t, c)) continue;
        b.len = 0;
        size_t end = i;
        for (;;) {
            uint32_t f = c < 128 ? ((c >= 'A' && c <= 'Z') ? c + 32 : c) : fts_fold(c, t->remove_diacritics);
            if (f && !tb_put(&b, f)) {
                tb_free(&b);
                return -1;
            }
            end = i;
            if (i >= len) break;
            size_t j = i;
            c = next_cp(text, len, &j);
            if (!(u61_is_token(t, c) || (c >= 128 && is_diacritic(c)))) break;
            i = j;
        }
        rc = fn(ctx, b.p, b.len, start, end);
    }
    tb_free(&b);
    return rc;
}

/* ---- trigram ---- */

static bool tri_configure(FtsTokenizer *t, const char *const *opts, int n, char *err, size_t errlen) {
    t->fold = true;
    bool rd = false;
    for (int i = 0; i + 1 < n; i += 2) {
        const char *k = opts[i], *v = opts[i + 1];
        bool on = v[0] == '1';
        if (!((v[0] == '0' || v[0] == '1') && !v[1])) {
            snprintf(err, errlen, "trigram option %s must be 0 or 1, found '%s'", k, v);
            return false;
        }
        if (!strcasecmp(k, "case_sensitive")) t->fold = !on;
        else if (!strcasecmp(k, "remove_diacritics")) rd = on;
        else {
            snprintf(err, errlen, "unknown trigram option '%s' (options: case_sensitive, remove_diacritics)", k);
            return false;
        }
    }
    if (rd && !t->fold) {
        snprintf(err, errlen, "trigram remove_diacritics 1 needs case_sensitive 0");
        return false;
    }
    t->remove_diacritics = rd ? 2 : 0;
    return true;
}

/* Next character with folding; characters that fold to 0 are skipped.
 * Returns false at the end of the text. *at = its byte offset. */
static bool tri_next(const FtsTokenizer *t, const char *text, size_t len, size_t *i, uint32_t *cp, size_t *at) {
    for (;;) {
        *at = *i;
        if (*i >= len) return false;
        uint32_t c = utf8_next(text, len, i);
        if (t->fold) c = fts_fold(c, t->remove_diacritics);
        if (c) {
            *cp = c;
            return true;
        }
    }
}

static int tri_tokenize(const FtsTokenizer *t, const char *text, size_t len, void *ctx, FtsTokenFn fn) {
    uint32_t ch[3];
    size_t st[3], i = 0, at;
    for (int k = 0; k < 3; k++)
        if (!tri_next(t, text, len, &i, &ch[k], &st[k])) return 0;
    for (;;) {
        uint32_t c = 0;
        bool more = tri_next(t, text, len, &i, &c, &at);
        char buf[12];
        size_t n = 0;
        for (int k = 0; k < 3; k++) n += (size_t)utf8_put(buf + n, ch[k]);
        int rc = fn(ctx, buf, n, st[0], at);
        if (rc || !more) return rc;
        ch[0] = ch[1], ch[1] = ch[2], ch[2] = c;
        st[0] = st[1], st[1] = st[2], st[2] = at;
    }
}

/* ---- registry ---- */

static const FtsKind kinds[] = {
    {"unicode61", u61_configure, u61_tokenize},
    {"trigram", tri_configure, tri_tokenize},
};

const char *fts_tokenizer_names(void) { return "unicode61, trigram"; }

FtsTokenizer *fts_tokenizer_new(const char *const *argv, int argc, int *unknown_name, char *err, size_t errlen) {
    *unknown_name = 0;
    const char *name = argc > 0 ? argv[0] : "unicode61";
    const FtsKind *kind = NULL;
    for (size_t i = 0; i < sizeof kinds / sizeof kinds[0]; i++)
        if (!strcasecmp(kinds[i].name, name)) kind = &kinds[i];
    if (!kind) {
        *unknown_name = 1;
        snprintf(err, errlen, "no such tokenizer: %s", name);
        return NULL;
    }
    int nopt = argc > 0 ? argc - 1 : 0;
    if (nopt % 2) {
        snprintf(err, errlen, "tokenizer %s: option '%s' has no value", kind->name, argv[argc - 1]);
        return NULL;
    }
    FtsTokenizer *t = calloc(1, sizeof *t);
    if (!t) {
        snprintf(err, errlen, "out of memory");
        return NULL;
    }
    t->kind = kind;
    if (!kind->configure(t, argv + (argc > 0 ? 1 : 0), nopt, err, errlen)) {
        fts_tokenizer_free(t);
        return NULL;
    }
    return t;
}

void fts_tokenizer_free(FtsTokenizer *t) {
    if (!t) return;
    free(t->exc);
    free(t);
}

int fts_tokenize(const FtsTokenizer *t, const char *text, size_t len, void *ctx, FtsTokenFn fn) {
    return t->kind->tokenize(t, text, len, ctx, fn);
}
