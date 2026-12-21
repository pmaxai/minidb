/* WordPiece tokenizer from tokenizer.json: see tokenizer.h. Follows the
 * Hugging Face `tokenizers` BertNormalizer, BertPreTokenizer and WordPiece
 * model. Added tokens ("added_tokens" with normalized false, e.g. "[MASK]"
 * or "[CLS]" written in the text) are split off the raw text first and
 * keep their ids, as tokenizers' AddedVocabulary does (case-sensitive,
 * leftmost-longest). Known gaps: no canonical reordering of combining
 * marks after decomposition (only matters for marks that are not Mn,
 * which stripping removes anyway); added tokens with normalized true or
 * with lstrip/rstrip/single_word are not matched. */
#include "tokenizer.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "arena.h"
#include "json.h"
#include "textutil.h"
#include "unicode.h"

struct Tokenizer {
    char *pool;            /* token bytes, back to back */
    uint32_t *off, *len;   /* per id; len = UINT32_MAX for unused ids */
    size_t nids;
    int32_t *slots;        /* open addressing: id or -1 */
    size_t mask;
    int32_t unk;
    char prefix[16];
    size_t prefix_len;
    size_t max_chars;
    size_t longest;        /* bytes of the longest token */
    bool clean_text, chinese, strip_accents, lowercase;
    int32_t before[4], after[4];  /* post-processor special tokens */
    int nbefore, nafter;
    /* per ASCII byte: what the full path does with it (ascii_table) */
    uint8_t ascii_act[128], ascii_ch[128];
    /* added tokens matched in the raw text (read_added) */
    char **added;
    uint32_t *added_len;
    int32_t *added_id;
    int nadded;
    uint8_t added_first[32]; /* bit per first byte */
};

enum { A_SLOW, A_SKIP, A_SPACE, A_PUNCT, A_CHAR };

static void ascii_table(Tokenizer *t);

void tokenizer_specials(const Tokenizer *t, const int32_t **before, int *nb, const int32_t **after, int *na) {
    *before = t->before;
    *nb = t->nbefore;
    *after = t->after;
    *na = t->nafter;
}

/* TemplateProcessing "single": [SpecialToken…] Sequence [SpecialToken…];
 * BertProcessing: cls … sep. */
static void read_specials(Tokenizer *t, const JNode *pp) {
    const char *type = json_str(pp, "type", "");
    if (strcmp(type, "TemplateProcessing") == 0) {
        const JNode *single = json_get(pp, "single");
        bool seen_seq = false;
        for (size_t i = 0; single && single->type == J_ARR && i < single->len; i++) {
            const JNode *it = single->items[i];
            if (json_get(it, "Sequence")) {
                seen_seq = true;
                continue;
            }
            const char *tok = json_str(json_get(it, "SpecialToken"), "id", NULL);
            int32_t id = tok ? tokenizer_id(t, tok) : -1;
            if (id < 0) continue;
            if (!seen_seq && t->nbefore < 4) t->before[t->nbefore++] = id;
            else if (seen_seq && t->nafter < 4) t->after[t->nafter++] = id;
        }
    } else if (strcmp(type, "BertProcessing") == 0) {
        const JNode *cls = json_get(pp, "cls"), *sep = json_get(pp, "sep");
        if (cls && cls->type == J_ARR && cls->len == 2 && cls->items[1]->type == J_NUM) {
            t->before[t->nbefore++] = (int32_t)cls->items[1]->num;
        }
        if (sep && sep->type == J_ARR && sep->len == 2 && sep->items[1]->type == J_NUM) {
            t->after[t->nafter++] = (int32_t)sep->items[1]->num;
        }
    }
}

static uint64_t fnv(uint64_t h, const char *s, size_t n) {
    for (size_t i = 0; i < n; i++) h = (h ^ (unsigned char)s[i]) * 0x100000001B3ull;
    return h;
}
#define FNV0 0xCBF29CE484222325ull

static bool token_is(const Tokenizer *t, int32_t id, const char *s, size_t n) {
    return t->len[id] == n && memcmp(t->pool + t->off[id], s, n) == 0;
}

/* Id of the token of these pl + n bytes, whose hash is h: the prefix (pl = 0
 * or its length), then s[0..n); or -1. */
static int32_t lookup(const Tokenizer *t, uint64_t h, size_t pl, const char *s, size_t n) {
    for (size_t i = (size_t)h & t->mask;; i = (i + 1) & t->mask) {
        int32_t id = t->slots[i];
        if (id < 0) return -1;
        const char *tok = t->pool + t->off[id];
        if (t->len[id] == pl + n && memcmp(tok, t->prefix, pl) == 0 && memcmp(tok + pl, s, n) == 0) return id;
    }
}

int32_t tokenizer_id(const Tokenizer *t, const char *tok) {
    const size_t n = strlen(tok);
    return lookup(t, fnv(FNV0, tok, n), 0, tok, n);
}
int32_t tokenizer_unk(const Tokenizer *t) { return t->unk; }
size_t tokenizer_vocab_size(const Tokenizer *t) { return t->nids; }

size_t tokenizer_median_chars(const Tokenizer *t) {
    size_t hist[257] = {0}, n = 0;
    for (size_t id = 0; id < t->nids; id++) {
        if (t->len[id] == UINT32_MAX) continue;
        size_t c = utf8_length(t->pool + t->off[id], t->len[id]);
        hist[c < 256 ? c : 256]++;
        n++;
    }
    if (n == 0) return 1;
    /* k-th smallest length (0-based) */
    size_t lo = 0, hi = 0, seen = 0;
    for (size_t c = 0; c <= 256; c++) {
        if (seen <= (n - 1) / 2 && (n - 1) / 2 < seen + hist[c]) lo = c;
        if (seen <= n / 2 && n / 2 < seen + hist[c]) hi = c;
        seen += hist[c];
    }
    return (lo + hi) / 2;
}

void tokenizer_free(Tokenizer *t) {
    if (!t) return;
    free(t->pool);
    free(t->off);
    free(t->len);
    free(t->slots);
    for (int i = 0; i < t->nadded; i++) free(t->added[i]);
    free(t->added);
    free(t->added_len);
    free(t->added_id);
    free(t);
}

static bool load_vocab(Tokenizer *t, const JIds *vocab, char *err, size_t errlen) {
    if (!vocab->n) {
        snprintf(err, errlen, "tokenizer.json: model.vocab is missing, or has ids that are not whole numbers");
        return false;
    }
    size_t bytes = 0, maxid = 0;
    for (const JId *v = vocab->v; v < vocab->v + vocab->n; v++) {
        if (v->id > maxid) maxid = v->id;
        if (v->len > t->longest) t->longest = v->len;
        bytes += v->len;
    }
    if (maxid > 100000000 || bytes > UINT32_MAX) {
        snprintf(err, errlen, "tokenizer.json: model.vocab is too large");
        return false;
    }
    t->nids = maxid + 1;
    t->pool = xmalloc(bytes + 1);
    t->off = xcalloc(t->nids, sizeof *t->off);
    t->len = xmalloc(t->nids * sizeof *t->len);
    memset(t->len, 0xFF, t->nids * sizeof *t->len);
    size_t cap = 16;
    while (cap < vocab->n * 2) cap *= 2;
    t->slots = xmalloc(cap * sizeof *t->slots);
    memset(t->slots, 0xFF, cap * sizeof *t->slots);
    t->mask = cap - 1;
    size_t at = 0;
    for (const JId *v = vocab->v; v < vocab->v + vocab->n; v++) {
        size_t s = (size_t)fnv(FNV0, v->key, v->len) & t->mask;
        while (t->slots[s] >= 0 && !token_is(t, t->slots[s], v->key, v->len)) s = (s + 1) & t->mask;
        if (t->slots[s] >= 0 || t->len[v->id] != UINT32_MAX) continue; /* duplicate */
        memcpy(t->pool + at, v->key, v->len);
        t->off[v->id] = (uint32_t)at;
        t->len[v->id] = v->len;
        at += v->len;
        t->slots[s] = (int32_t)v->id;
    }
    return true;
}

/* "added_tokens": the ones matched on the raw text (see the top). */
static void read_added(Tokenizer *t, const JNode *arr) {
    if (!arr || arr->type != J_ARR || arr->len == 0) return;
    t->added = xcalloc(arr->len, sizeof *t->added);
    t->added_len = xcalloc(arr->len, sizeof *t->added_len);
    t->added_id = xcalloc(arr->len, sizeof *t->added_id);
    for (size_t i = 0; i < arr->len; i++) {
        const JNode *a = arr->items[i];
        const char *content = json_str(a, "content", "");
        double id = json_num(a, "id", -1);
        bool normalized = json_bool(a, "normalized", !json_bool(a, "special", false));
        if (normalized || json_bool(a, "lstrip", false) || json_bool(a, "rstrip", false) ||
            json_bool(a, "single_word", false) || !content[0] || id < 0 || id >= (double)t->nids) {
            continue;
        }
        size_t len = strlen(content);
        t->added[t->nadded] = xmalloc(len + 1);
        memcpy(t->added[t->nadded], content, len + 1);
        t->added_len[t->nadded] = (uint32_t)len;
        t->added_id[t->nadded++] = (int32_t)id;
        unsigned char b = (unsigned char)content[0];
        t->added_first[b >> 3] |= (uint8_t)(1u << (b & 7));
    }
}

/* The longest added token starting at text[i] (its index), or -1. */
static int added_at(const Tokenizer *t, const char *text, size_t n, size_t i) {
    int best = -1;
    for (int k = 0; k < t->nadded; k++) {
        uint32_t l = t->added_len[k];
        if (l <= n - i && (best < 0 || l > t->added_len[best]) && memcmp(text + i, t->added[k], l) == 0) best = k;
    }
    return best;
}

static bool configure(Tokenizer *t, const JNode *root, const JIds *vocab, char *err, size_t errlen) {
    const JNode *model = json_get(root, "model");
    const char *type = json_str(model, "type", "?");
    if (strcmp(type, "WordPiece") != 0) {
        snprintf(err, errlen, "tokenizer model type %s is not supported yet (supported: WordPiece)", type);
        return false;
    }
    const JNode *norm = json_get(root, "normalizer");
    if (norm && norm->type == J_OBJ) {
        const char *nt = json_str(norm, "type", "?");
        if (strcmp(nt, "BertNormalizer") != 0) {
            snprintf(err, errlen, "normalizer %s is not supported yet (supported: BertNormalizer)", nt);
            return false;
        }
        t->clean_text = json_bool(norm, "clean_text", true);
        t->chinese = json_bool(norm, "handle_chinese_chars", true);
        t->lowercase = json_bool(norm, "lowercase", true);
        t->strip_accents = json_bool(norm, "strip_accents", t->lowercase); /* null: as lowercase */
    }
    const JNode *pre = json_get(root, "pre_tokenizer");
    const char *pt = pre && pre->type == J_OBJ ? json_str(pre, "type", "?") : "?";
    if (strcmp(pt, "BertPreTokenizer") != 0) {
        snprintf(err, errlen, "pre-tokenizer %s is not supported yet (supported: BertPreTokenizer)", pt);
        return false;
    }
    if (!load_vocab(t, vocab, err, errlen)) return false;
    const char *prefix = json_str(model, "continuing_subword_prefix", "##");
    t->prefix_len = strlen(prefix) < sizeof t->prefix ? strlen(prefix) : 0;
    memcpy(t->prefix, prefix, t->prefix_len);
    t->max_chars = (size_t)json_num(model, "max_input_chars_per_word", 100);
    t->unk = tokenizer_id(t, json_str(model, "unk_token", "[UNK]"));
    read_specials(t, json_get(root, "post_processor"));
    read_added(t, json_get(root, "added_tokens"));
    return true;
}

Tokenizer *tokenizer_load(const char *dir, char *err, size_t errlen) {
    char path[PATH_MAX];
    int pn = snprintf(path, sizeof path, "%s/tokenizer.json", dir);
    size_t n;
    char *text = pn > 0 && (size_t)pn < sizeof path ? read_whole_file(path, &n) : NULL;
    if (!text) {
        snprintf(err, errlen, "cannot read tokenizer.json in %s", dir);
        return NULL;
    }
    Arena a;
    arena_init(&a, 256 * 1024);
    JIds vocab;
    JNode *root = json_parse_ids(&a, text, n, "vocab", &vocab);
    Tokenizer *t = xcalloc(1, sizeof *t);
    bool ok = root != NULL;
    if (!ok) snprintf(err, errlen, "tokenizer.json in %s is not valid JSON", dir);
    ok = ok && configure(t, root, &vocab, err, errlen);
    arena_free(&a);
    free(text);
    if (!ok) {
        tokenizer_free(t);
        return NULL;
    }
    ascii_table(t);
    return t;
}

static bool is_cjk(uint32_t c) {
    return (c >= 0x4E00 && c <= 0x9FFF) || (c >= 0x3400 && c <= 0x4DBF) || (c >= 0x20000 && c <= 0x2A6DF) ||
           (c >= 0x2A700 && c <= 0x2B73F) || (c >= 0x2B740 && c <= 0x2B81F) || (c >= 0x2B820 && c <= 0x2CEAF) ||
           (c >= 0xF900 && c <= 0xFAFF) || (c >= 0x2F800 && c <= 0x2FA1F);
}

static bool is_punct(uint32_t c) {
    if (c < 0x80) return (c >= 33 && c <= 47) || (c >= 58 && c <= 64) || (c >= 91 && c <= 96) || (c >= 123 && c <= 126);
    return uc_class(c) == UC_PUNCT;
}

typedef struct Enc {
    const Tokenizer *t;
    IdVec *ids;
    size_t limit;          /* stop once ids->len reaches it (SIZE_MAX = none) */
    char word[512];        /* current word, UTF-8 */
    size_t wlen, wchars;
    bool too_long;         /* word longer than the buffer or max_chars */
} Enc;

static void push(Enc *e, int32_t id) {
    if (e->ids->len < e->limit && id >= 0) vec_push(e->ids, id);
}

/* Greedy longest-match-first split of the current word. */
static void flush_word(Enc *e) {
    const Tokenizer *t = e->t;
    if (e->wchars == 0) return;
    if (e->too_long || e->wchars > t->max_chars) {
        push(e, t->unk);
    } else {
        int32_t sub[512];
        size_t nsub = 0, start = 0;
        while (start < e->wlen) {
            /* the hashes of all beginnings of what is left, in one pass */
            const size_t pl = start ? t->prefix_len : 0;
            size_t end = e->wlen;
            if (end - start + pl > t->longest) {
                end = start + (t->longest > pl ? t->longest - pl : 0);
                while (end > start && ((unsigned char)e->word[end] & 0xC0) == 0x80) end--;
            }
            uint64_t h[sizeof e->word + 1];
            h[start] = fnv(FNV0, t->prefix, pl);
            for (size_t i = start; i < end; i++) h[i + 1] = fnv(h[i], e->word + i, 1);
            int32_t id = -1;
            while (end > start) {
                id = lookup(t, h[end], pl, e->word + start, end - start);
                if (id >= 0) break;
                do end--; while (end > start && ((unsigned char)e->word[end] & 0xC0) == 0x80);
            }
            if (id < 0) {
                nsub = 0;
                sub[nsub++] = t->unk;
                break;
            }
            sub[nsub++] = id;
            start = end;
        }
        for (size_t i = 0; i < nsub; i++) push(e, sub[i]);
    }
    e->wlen = e->wchars = 0;
    e->too_long = false;
}

static void add_char(Enc *e, uint32_t c) {
    if (uc_is_white_space(c)) {
        flush_word(e);
        return;
    }
    if (is_punct(c)) {
        flush_word(e);
        e->wlen = (size_t)utf8_put(e->word, c);
        e->wchars = 1;
        flush_word(e);
        return;
    }
    if (e->wlen + 4 > sizeof e->word) e->too_long = true;
    else e->wlen += (size_t)utf8_put(e->word + e->wlen, c);
    e->wchars++;
}

/* Accent stripping (decompose, drop Mn) and lowercasing of one char. */
static void add_normalized(Enc *e, uint32_t c) {
    const Tokenizer *t = e->t;
    uint32_t d[4];
    int nd = 1;
    d[0] = c;
    if (t->strip_accents) nd = uc_decompose(c, d);
    for (int i = 0; i < nd; i++) {
        if (t->strip_accents && uc_class(d[i]) == UC_MN) continue;
        if (t->lowercase) {
            uint32_t lo[2];
            int nl = uc_lower_full(d[i], lo);
            for (int k = 0; k < nl; k++) add_char(e, lo[k]);
        } else {
            add_char(e, d[i]);
        }
    }
}

/* The full path's decision for each ASCII byte (clean-up, accents,
 * lowercase, white space, punctuation), worked out once with the same
 * functions; A_SLOW where it would not be one plain ASCII char. */
static void ascii_table(Tokenizer *t) {
    for (uint32_t c = 0; c < 128; c++) {
        uint32_t x = c;
        uint8_t act = A_SLOW;
        t->ascii_ch[c] = 0;
        if (t->clean_text) {
            if (x == 0 || (uc_class(x) == UC_OTHER && x != '\t' && x != '\n' && x != '\r')) {
                t->ascii_act[c] = A_SKIP;
                continue;
            }
            if (x == '\t' || x == '\n' || x == '\r' || uc_is_white_space(x)) x = ' ';
        }
        if (t->chinese && is_cjk(x)) {
            t->ascii_act[c] = A_SLOW;
            continue;
        }
        uint32_t d[4];
        int nd = 1;
        d[0] = x;
        if (t->strip_accents) nd = uc_decompose(x, d);
        if (nd == 1 && d[0] < 128 && !(t->strip_accents && uc_class(d[0]) == UC_MN)) {
            uint32_t lo[2] = {d[0], 0};
            int nl = 1;
            if (t->lowercase) nl = uc_lower_full(d[0], lo);
            if (nl == 1 && lo[0] < 128) {
                x = lo[0];
                act = uc_is_white_space(x) ? A_SPACE : is_punct(x) ? A_PUNCT : A_CHAR;
                t->ascii_ch[c] = (uint8_t)x;
            }
        }
        t->ascii_act[c] = act;
    }
}

void tokenizer_encode(const Tokenizer *t, const char *text, size_t n, IdVec *ids, size_t max) {
    Enc e = {.t = t, .ids = ids, .limit = max ? ids->len + max : SIZE_MAX};
    for (size_t i = 0; i < n && ids->len < e.limit;) {
        unsigned char b = (unsigned char)text[i];
        if ((t->added_first[b >> 3] >> (b & 7)) & 1) {
            int k = added_at(t, text, n, i);
            if (k >= 0) { /* its own piece: ends the word before it */
                flush_word(&e);
                push(&e, t->added_id[k]);
                i += t->added_len[k];
                continue;
            }
        }
        if (b < 128 && t->ascii_act[b] != A_SLOW) { /* the same steps as below, from the table */
            i++;
            switch (t->ascii_act[b]) {
            case A_SKIP: continue;
            case A_SPACE: flush_word(&e); continue;
            case A_PUNCT:
                flush_word(&e);
                e.word[0] = (char)t->ascii_ch[b];
                e.wlen = e.wchars = 1;
                flush_word(&e);
                continue;
            default:
                if (e.wlen + 4 > sizeof e.word) e.too_long = true;
                else e.word[e.wlen++] = (char)t->ascii_ch[b];
                e.wchars++;
                continue;
            }
        }
        uint32_t c = utf8_next(text, n, &i);
        if (t->clean_text) {
            if (c == 0 || c == 0xFFFD || (uc_class(c) == UC_OTHER && c != '\t' && c != '\n' && c != '\r')) continue;
            if (c == '\t' || c == '\n' || c == '\r' || uc_is_white_space(c)) c = ' ';
        }
        if (t->chinese && is_cjk(c)) {
            add_char(&e, ' ');
            add_normalized(&e, c);
            add_char(&e, ' ');
            continue;
        }
        add_normalized(&e, c);
    }
    flush_word(&e);
}
