/* JSON reader: see json.h. Recursive descent with a depth limit. */
#include "json.h"

#include <stdlib.h>
#include <string.h>

#include "util.h"
#include "value.h"

typedef struct JP {
    Arena *a;
    const char *s;
    size_t n, i;
    int depth;
    bool failed;
    const char *name; /* json_parse_ids */
    JIds *ids;
} JP;

static void skip_ws(JP *p) {
    while (p->i < p->n && (p->s[p->i] == ' ' || p->s[p->i] == '\t' || p->s[p->i] == '\n' || p->s[p->i] == '\r')) {
        p->i++;
    }
}

static JNode *fail(JP *p) {
    p->failed = true;
    return NULL;
}

static int hexval(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool read_u16(JP *p, unsigned *out) {
    if (p->n - p->i < 4) return false;
    unsigned v = 0;
    for (int k = 0; k < 4; k++) {
        int h = hexval(p->s[p->i + (size_t)k]);
        if (h < 0) return false;
        v = v * 16 + (unsigned)h;
    }
    p->i += 4;
    *out = v;
    return true;
}

static size_t put_utf8(char *o, unsigned cp) {
    if (cp < 0x80) {
        o[0] = (char)cp;
        return 1;
    }
    if (cp < 0x800) {
        o[0] = (char)(0xC0 | (cp >> 6));
        o[1] = (char)(0x80 | (cp & 0x3F));
        return 2;
    }
    if (cp < 0x10000) {
        o[0] = (char)(0xE0 | (cp >> 12));
        o[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        o[2] = (char)(0x80 | (cp & 0x3F));
        return 3;
    }
    o[0] = (char)(0xF0 | (cp >> 18));
    o[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
    o[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
    o[3] = (char)(0x80 | (cp & 0x3F));
    return 4;
}

/* At the opening quote. Decoded text is never longer than the source. */
static char *parse_string(JP *p, size_t *len) {
    p->i++;
    size_t start = p->i;
    while (p->i < p->n && p->s[p->i] != '"') p->i += p->s[p->i] == '\\' ? 2 : 1;
    if (p->i >= p->n) return NULL;
    size_t end = p->i;
    char *o = arena_alloc_raw(p->a, end - start + 1);
    size_t k = 0;
    for (size_t j = start; j < end;) {
        char c = p->s[j++];
        if (c != '\\') {
            o[k++] = c;
            continue;
        }
        c = p->s[j++];
        switch (c) {
        case 'n': o[k++] = '\n'; break;
        case 't': o[k++] = '\t'; break;
        case 'r': o[k++] = '\r'; break;
        case 'b': o[k++] = '\b'; break;
        case 'f': o[k++] = '\f'; break;
        case 'u': {
            JP q = *p;
            q.i = j;
            unsigned cp;
            if (!read_u16(&q, &cp)) return NULL;
            if (cp >= 0xD800 && cp < 0xDC00 && q.i + 6 <= end && p->s[q.i] == '\\' && p->s[q.i + 1] == 'u') {
                unsigned lo;
                JP r = q;
                r.i += 2;
                if (read_u16(&r, &lo) && lo >= 0xDC00 && lo < 0xE000) {
                    cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                    q.i = r.i;
                }
            }
            if (cp >= 0xD800 && cp < 0xE000) cp = 0xFFFD; /* lone surrogate */
            k += put_utf8(o + k, cp);
            j = q.i;
            break;
        }
        default: o[k++] = c; break; /* \" \\ \/ */
        }
    }
    o[k] = 0;
    p->i = end + 1;
    *len = k;
    return o;
}

static JNode *parse_value(JP *p);

static JNode *new_node(JP *p, JType t) {
    JNode *nd = arena_alloc(p->a, sizeof(JNode));
    nd->type = t;
    return nd;
}

/* From s[i] on, the first quote or backslash (n: none). */
static size_t next_quote(const char *s, size_t i, size_t n) {
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    const uint64_t ones = 0x0101010101010101ull, high = ones << 7;
    for (; i + 8 <= n; i += 8) {
        uint64_t x;
        memcpy(&x, s + i, 8);
        const uint64_t q = x ^ (ones * '"'), b = x ^ (ones * '\\');
        const uint64_t hit = (((q - ones) & ~q) | ((b - ones) & ~b)) & high; /* (exact up to the first) */
        if (hit) return i + (size_t)__builtin_ctzll(hit) / 8;
    }
#endif
    while (i < n && s[i] != '"' && s[i] != '\\') i++;
    return i;
}

/* The member at p->i, `"key": digits`; false: something else. */
static bool parse_id(JP *p, JId *x) {
    skip_ws(p);
    if (p->i >= p->n || p->s[p->i] != '"') return false;
    const size_t from = p->i + 1, to = next_quote(p->s, from, p->n);
    x->key = p->s + from;
    size_t len = to - from;
    if (to < p->n && p->s[to] == '"') p->i = to + 1;
    else if (!(x->key = parse_string(p, &len))) return false;
    x->len = (uint32_t)len;
    skip_ws(p);
    if (p->i >= p->n || p->s[p->i++] != ':') return false;
    skip_ws(p);
    const size_t first = p->i;
    uint32_t id = 0;
    while (p->i < p->n && p->i - first < 9 && p->s[p->i] >= '0' && p->s[p->i] <= '9') id = id * 10 + (uint32_t)(p->s[p->i++] - '0');
    x->id = id;
    return p->i > first;
}

/* At the opening brace of an object that may be p->ids; false: it is not,
 * and nothing has happened. */
static bool parse_ids(JP *p) {
    const size_t start = p->i++;
    JId *v = arena_alloc_raw(p->a, sizeof *v * ((p->n - start) / 5 + 1)); /* (`"":1,`; only the used part is ever touched) */
    for (size_t n = 0; parse_id(p, &v[n]);) {
        n++;
        skip_ws(p);
        if (p->i >= p->n || (p->s[p->i] != ',' && p->s[p->i] != '}')) break;
        if (p->s[p->i++] == ',') continue;
        *p->ids = (JIds){v, n};
        return true;
    }
    p->i = start;
    return false;
}

static JNode *parse_container(JP *p, bool obj) {
    if (++p->depth > 200) return fail(p);
    p->i++;
    VEC(JNode *) items = {0};
    VEC(char *) keys = {0};
    VEC(size_t) klens = {0};
    skip_ws(p);
    char close = obj ? '}' : ']';
    if (p->i < p->n && p->s[p->i] == close) {
        p->i++;
    } else {
        for (;;) {
            skip_ws(p);
            JNode *v = NULL;
            if (obj) {
                size_t kl = 0;
                char *k = p->i < p->n && p->s[p->i] == '"' ? parse_string(p, &kl) : NULL;
                skip_ws(p);
                if (!k || p->i >= p->n || p->s[p->i] != ':') goto bad;
                p->i++;
                vec_push(&keys, k);
                vec_push(&klens, kl);
                if (p->ids && !p->ids->n && strcmp(k, p->name) == 0) {
                    skip_ws(p);
                    if (p->i < p->n && p->s[p->i] == '{' && parse_ids(p)) v = new_node(p, J_NULL);
                }
            }
            if (!v) v = parse_value(p);
            if (!v) goto bad;
            vec_push(&items, v);
            skip_ws(p);
            if (p->i < p->n && p->s[p->i] == ',') {
                p->i++;
                continue;
            }
            if (p->i < p->n && p->s[p->i] == close) {
                p->i++;
                break;
            }
            goto bad;
        }
    }
    JNode *nd = new_node(p, obj ? J_OBJ : J_ARR);
    nd->len = items.len;
    nd->items = arena_alloc_raw(p->a, sizeof(JNode *) * (items.len + 1));
    if (items.len) memcpy(nd->items, items.items, sizeof(JNode *) * items.len);
    if (obj) {
        nd->keys = arena_alloc_raw(p->a, sizeof(char *) * (keys.len + 1));
        nd->key_lens = arena_alloc_raw(p->a, sizeof(size_t) * (keys.len + 1));
        if (keys.len) {
            memcpy(nd->keys, keys.items, sizeof(char *) * keys.len);
            memcpy(nd->key_lens, klens.items, sizeof(size_t) * keys.len);
        }
    }
    vec_free(&items);
    vec_free(&keys);
    vec_free(&klens);
    p->depth--;
    return nd;
bad:
    vec_free(&items);
    vec_free(&keys);
    vec_free(&klens);
    return fail(p);
}

static bool word(JP *p, const char *w) {
    size_t l = strlen(w);
    if (p->n - p->i < l || memcmp(p->s + p->i, w, l) != 0) return false;
    p->i += l;
    return true;
}

static JNode *parse_value(JP *p) {
    skip_ws(p);
    if (p->i >= p->n) return fail(p);
    char c = p->s[p->i];
    if (c == '{' || c == '[') return parse_container(p, c == '{');
    if (c == '"') {
        JNode *nd = new_node(p, J_STR);
        nd->str = parse_string(p, &nd->len);
        return nd->str ? nd : fail(p);
    }
    if ((c == 't' || c == 'f') && (word(p, "true") || word(p, "false"))) {
        JNode *nd = new_node(p, J_BOOL);
        nd->b = p->s[p->i - 1] == 'e' && p->s[p->i - 2] == 'u';
        return nd;
    }
    if (c == 'n' && word(p, "null")) return new_node(p, J_NULL);
    if (c == '-' || (c >= '0' && c <= '9')) {
        /* a plain integer of up to 15 digits is exact as a double: no
         * strtod (vocabularies are tens of thousands of these) */
        size_t d0 = p->i + (c == '-'), j = d0;
        uint64_t v = 0;
        while (j < p->n && j - d0 < 15 && p->s[j] >= '0' && p->s[j] <= '9') v = v * 10 + (uint64_t)(p->s[j++] - '0');
        if (j > d0 && (j >= p->n || !strchr("+-0123456789.eE", p->s[j]) || !p->s[j])) {
            JNode *nd = new_node(p, J_NUM);
            nd->num = c == '-' ? -(double)v : (double)v;
            nd->raw = p->s + p->i;
            nd->raw_len = j - p->i;
            p->i = j;
            return nd;
        }
        j = p->i;
        while (j < p->n && strchr("+-0123456789.eE", p->s[j])) j++;
        if (j - p->i >= 64) return fail(p);
        JNode *nd = new_node(p, J_NUM);
        if (parse_double(p->s + p->i, j - p->i, &nd->num) != j - p->i) return fail(p);
        nd->raw = p->s + p->i;
        nd->raw_len = j - p->i;
        p->i = j;
        return nd;
    }
    return fail(p);
}

static JNode *parse_all(JP p, size_t *err_off) {
    JNode *root = parse_value(&p);
    if (root) {
        skip_ws(&p);
        if (p.i != p.n) root = NULL;
    }
    if (!root && err_off) *err_off = p.i;
    return root;
}

JNode *json_parse(Arena *a, const char *s, size_t n, size_t *err_off) {
    return parse_all((JP){.a = a, .s = s, .n = n}, err_off);
}

JNode *json_parse_ids(Arena *a, const char *s, size_t n, const char *name, JIds *ids) {
    *ids = (JIds){0};
    return parse_all((JP){.a = a, .s = s, .n = n, .name = name, .ids = ids}, NULL);
}

const JNode *json_get(const JNode *obj, const char *key) {
    if (!obj || obj->type != J_OBJ) return NULL;
    size_t kl = strlen(key);
    for (size_t i = 0; i < obj->len; i++) {
        if (obj->key_lens[i] == kl && memcmp(obj->keys[i], key, kl) == 0) return obj->items[i];
    }
    return NULL;
}

double json_num(const JNode *obj, const char *key, double dflt) {
    const JNode *v = json_get(obj, key);
    return v && v->type == J_NUM ? v->num : dflt;
}

const char *json_str(const JNode *obj, const char *key, const char *dflt) {
    const JNode *v = json_get(obj, key);
    return v && v->type == J_STR ? v->str : dflt;
}

bool json_bool(const JNode *obj, const char *key, bool dflt) {
    const JNode *v = json_get(obj, key);
    return v && v->type == J_BOOL ? v->b : dflt;
}
