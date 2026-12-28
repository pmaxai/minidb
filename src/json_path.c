/* Paths into JSON values (jsonv.h): looking up, changing, and the rows of
 * json_each and json_tree. */
#include "jsonv.h"

#include "util.h"

#include <string.h>

/* ---- paths (parsed step by step while walking, as SQLite does: a
 * malformed step is an error only when the walk reaches it) ---- */

/* A key as a path names it. */
typedef struct PathKey {
    const char *s; /* as written; */
    size_t n;
    Jv *esc;       /* … between quotes and with a backslash: as in a JSON text, so this is the label (else NULL) */
} PathKey;

/* Does object label k (escaped content) name the same as key? Where one is
 * written with escapes, a zero byte ends both, as in SQLite. */
static bool key_eq(const Jv *k, const PathKey *key) {
    if (!key->esc && k->n == key->n && memcmp(k->s, key->s, k->n) == 0 && !memchr(k->s, '\\', k->n)) return true;
    if (!key->esc && !memchr(k->s, '\\', k->n)) return false;
    Arena tmp;
    arena_init(&tmp, 256);
    const Value x = jv_unescape(&tmp, k->s, k->n), y = key->esc ? jv_unescape(&tmp, key->esc->s, key->esc->n) : v_text(key->s, (uint32_t)key->n);
    const size_t nx = x.n ? strnlen(x.u.s, x.n) : 0, ny = y.n ? strnlen(y.u.s, y.n) : 0;
    const bool eq = nx == ny && (!nx || memcmp(x.u.s, y.u.s, nx) == 0);
    arena_free(&tmp);
    return eq;
}

/* A '.' step at p: the key (made in a) and where the step ends; false = path error. */
static bool key_step(Arena *a, const char *p, const char *end, PathKey *key, const char **next) {
    p++;
    *key = (PathKey){0};
    if (p < end && *p == '"') {
        const char *q = p + 1;
        bool esc = false;
        for (; q < end && *q != '"'; q++) {
            if (*q == '\\' && q + 1 < end) q++, esc = true;
        }
        if (q >= end) return false;
        key->s = p + 1;
        key->n = (size_t)(q - p - 1);
        *next = q + 1;
        if (esc) key->esc = jv_parse(a, p, key->n + 2, NULL); /* (what is no JSON text is taken as it is) */
        return true;
    }
    const char *q = p;
    while (q < end && *q != '.' && *q != '[') q++;
    if (q == p) return false;
    key->s = p;
    key->n = (size_t)(q - p);
    *next = q;
    return true;
}

/* A '[' step at p on an array of n elements: the index (n or more: not
 * there) and where the step ends; false = path error. */
static bool index_step(const char *p, const char *end, uint32_t n, uint64_t *ix, const char **next) {
    const char *q = p + 1;
    uint64_t k = 0;
    while (q < end && *q >= '0' && *q <= '9') {
        if (k < (1ull << 40)) k = k * 10 + (uint64_t)(*q - '0');
        q++;
    }
    if (q - p < 2 || q >= end || *q != ']') {
        if (p + 1 < end && p[1] == '#') {
            k = n;
            q = p + 2;
            if (q + 1 < end && *q == '-' && q[1] >= '0' && q[1] <= '9') {
                uint64_t nn = 0;
                q++;
                while (q < end && *q >= '0' && *q <= '9') {
                    if (nn < (1ull << 40)) nn = nn * 10 + (uint64_t)(*q - '0');
                    q++;
                }
                k = nn > n ? UINT64_MAX : n - nn;
            }
            if (q >= end || *q != ']') return false;
        } else {
            return false;
        }
    }
    *ix = k;
    *next = q + 1;
    return true;
}

static JvRc find_rec(Arena *a, Jv *v, const char *p, const char *end, Jv **out) {
    while (p < end) {
        const char *next;
        if (*p == '.') {
            PathKey key;
            if (!key_step(a, p, end, &key, &next)) return JV_PATHERR;
            if (v->t != JV_OBJECT) return JV_NOTFOUND;
            Jv *f = NULL;
            for (uint32_t i = 0; i + 1 < v->nk; i += 2) {
                if (key_eq(v->kids[i], &key)) {
                    f = v->kids[i + 1];
                    break;
                }
            }
            if (!f) return JV_NOTFOUND;
            v = f;
        } else if (*p == '[') {
            if (v->t != JV_ARRAY) return JV_NOTFOUND;
            uint64_t ix;
            if (!index_step(p, end, v->nk, &ix, &next)) return JV_PATHERR;
            if (ix >= v->nk) return JV_NOTFOUND;
            v = v->kids[ix];
        } else {
            return JV_PATHERR;
        }
        p = next;
    }
    *out = v;
    return JV_FOUND;
}

JvRc jv_find(Jv *root, const char *path, size_t n, Jv **out) {
    *out = NULL;
    if (!n || path[0] != '$') return JV_PATHERR;
    Arena keys;
    arena_init(&keys, 256);
    const JvRc rc = find_rec(&keys, root, path + 1, path + n, out);
    arena_free(&keys);
    return rc;
}

static Jv *key_node(Arena *a, const PathKey *key) {
    if (key->esc) return key->esc;
    StrBuf sb;
    sb_init(&sb);
    jv_escape(&sb, key->s, key->n);
    Jv *k = jv_new(a, JV_TEXT);
    k->s = arena_strndup(a, sb.buf ? sb.buf : "", sb.len);
    k->n = k->raw_n = (uint32_t)sb.len;
    sb_free(&sb);
    return k;
}

static JvRc edit_rec(Arena *a, Jv *v, const char *p, const char *end, JvEdit how, Jv *val);

/* The value the rest of a path makes when it is missing (set/insert):
 * containers on the way, val at the end. */
static JvRc create_rest(Arena *a, const char *p, const char *end, JvEdit how, Jv *val, Jv **out) {
    if (p == end) {
        *out = val;
        return JV_FOUND;
    }
    if (*p != '.' && *p != '[') return JV_PATHERR;
    Jv *c = jv_new(a, *p == '.' ? JV_OBJECT : JV_ARRAY);
    JvRc rc = edit_rec(a, c, p, end, how, val);
    if (rc == JV_FOUND) *out = c;
    return rc;
}

/* One step of an edit on container v (p at '.' or '['). FOUND: the
 * target was there or was created. */
static JvRc edit_rec(Arena *a, Jv *v, const char *p, const char *end, JvEdit how, Jv *val) {
    const char *next;
    if (*p == '.') {
        PathKey key;
        if (!key_step(a, p, end, &key, &next)) return JV_PATHERR;
        if (v->t != JV_OBJECT) return JV_NOTFOUND;
        for (uint32_t i = 0; i + 1 < v->nk; i += 2) {
            if (!key_eq(v->kids[i], &key)) continue;
            if (next < end) return edit_rec(a, v->kids[i + 1], next, end, how, val);
            if (how == JV_EDIT_REMOVE) {
                memmove(v->kids + i, v->kids + i + 2, sizeof(Jv *) * (v->nk - i - 2));
                v->nk -= 2;
            } else if (how == JV_EDIT_ARRAY) {
                return JV_NOARRAY;
            } else if (how != JV_EDIT_INSERT) {
                v->kids[i + 1] = val;
            }
            return JV_FOUND;
        }
        if (how == JV_EDIT_REPLACE || how == JV_EDIT_REMOVE) return JV_NOTFOUND;
        if (how == JV_EDIT_ARRAY && end[-1] != ']') return JV_NOARRAY;
        Jv *nv = NULL;
        JvRc rc = create_rest(a, next, end, how, val, &nv);
        if (rc != JV_FOUND) return rc;
        jv_push(a, v, key_node(a, &key));
        jv_push(a, v, nv);
        return JV_FOUND;
    }
    if (*p == '[') {
        if (v->t != JV_ARRAY) return JV_NOTFOUND;
        uint64_t ix;
        if (!index_step(p, end, v->nk, &ix, &next)) return JV_PATHERR;
        if (ix < v->nk) {
            if (next < end) return edit_rec(a, v->kids[ix], next, end, how, val);
            if (how == JV_EDIT_REMOVE) {
                memmove(v->kids + ix, v->kids + ix + 1, sizeof(Jv *) * (size_t)(v->nk - ix - 1));
                v->nk--;
            } else if (how == JV_EDIT_ARRAY) {
                jv_push(a, v, val);
                memmove(v->kids + ix + 1, v->kids + ix, sizeof(Jv *) * (size_t)(v->nk - 1 - ix));
                v->kids[ix] = val;
            } else if (how != JV_EDIT_INSERT) {
                v->kids[ix] = val;
            }
            return JV_FOUND;
        }
        if (ix != v->nk || how == JV_EDIT_REPLACE || how == JV_EDIT_REMOVE) return JV_NOTFOUND;
        Jv *nv = NULL;
        JvRc rc = create_rest(a, next, end, how, val, &nv);
        if (rc == JV_FOUND) jv_push(a, v, nv);
        return rc;
    }
    return JV_PATHERR;
}

JvRc jv_edit(Arena *a, Jv **root, const char *path, size_t n, JvEdit how, Jv *val) {
    if (!n || path[0] != '$') return JV_PATHERR;
    if (n == 1) {
        if (how == JV_EDIT_ARRAY) return JV_NOARRAY;
        if (how == JV_EDIT_REMOVE) *root = NULL;
        else if (how != JV_EDIT_INSERT) *root = val;
        return JV_FOUND;
    }
    return edit_rec(a, *root, path + 1, path + n, how, val);
}

/* ---- json_each / json_tree ---- */

/* Bytes of v in SQLite's binary JSON (for id/parent): a 1-9 byte header,
 * then the payload (numbers and strings as written in the input). */
static uint64_t hdr_size(uint64_t payload) {
    return payload <= 11 ? 1 : payload <= 0xff ? 2 : payload <= 0xffff ? 3 : payload <= 0xffffffffull ? 5 : 9;
}

static uint64_t payload_size(const Jv *v) {
    switch (v->t) {
    case JV_INT:
    case JV_REAL:
    case JV_TEXT: return v->raw_n;
    case JV_ARRAY:
    case JV_OBJECT: {
        uint64_t s = 0;
        for (uint32_t i = 0; i < v->nk; i++) {
            uint64_t p = payload_size(v->kids[i]);
            s += hdr_size(p) + p;
        }
        return s;
    }
    default: return 0;
    }
}

static uint64_t node_size(const Jv *v) {
    uint64_t p = payload_size(v);
    return hdr_size(p) + p;
}

typedef struct Walk {
    Arena *a;
    JvRowFn fn;
    void *ud;
    StrBuf full;
    bool tree;
} Walk;

/* ".key" as it is written, but for a " between two ' (quoted unless it is a letter then letters/digits). */
static void put_step_key(StrBuf *sb, const Jv *k) {
    const char *s = k->raw ? k->raw : k->s;
    const uint32_t n = k->raw ? k->raw_n : k->n;
    bool plain = n > 0 && ((s[0] | 0x20) >= 'a' && (s[0] | 0x20) <= 'z');
    for (uint32_t i = 1; plain && i < n; i++) {
        char c = s[i];
        plain = ((c | 0x20) >= 'a' && (c | 0x20) <= 'z') || (c >= '0' && c <= '9');
    }
    sb_putc(sb, '.');
    if (!plain) sb_putc(sb, '"');
    if (plain || !memchr(s, '"', n)) sb_append(sb, s, n);
    else for (uint32_t i = 0; i < n; i++) {
        if (s[i] == '"') sb_putc(sb, '\\');
        if (s[i] == '\\' && i + 1 < n) sb_putc(sb, s[i++]);
        sb_putc(sb, s[i]);
    }
    if (!plain) sb_putc(sb, '"');
}

/* The children of container v (its node at offset vid, its row id pid,
 * its path text in w->full): a row each, and for a tree everything below. */
static void walk_kids_at(Walk *w, const Jv *v, uint64_t vid, int64_t pid) {
    size_t me = w->full.len;
    uint64_t off = vid + hdr_size(payload_size(v));
    for (uint32_t i = 0; i < v->nk; i++) {
        const Jv *kid = v->kids[i];
        w->full.len = me;
        const Jv *val = kid;
        Value key;
        uint64_t at = off, node = off;
        if (v->t == JV_OBJECT) {
            val = v->kids[i + 1];
            put_step_key(&w->full, kid);
            key = jv_unescape(w->a, kid->s, kid->n);
            node = off + node_size(kid); /* the value sits after its label */
            off += node_size(kid) + node_size(val);
            i++;
        } else {
            sb_printf(&w->full, "[%u]", i);
            key = v_int(i);
            off += node_size(kid);
        }
        w->fn(w->ud, val, key, (int64_t)at, w->tree ? pid : -1, w->full.buf, w->full.len, w->full.buf, me);
        if (w->tree && (val->t == JV_ARRAY || val->t == JV_OBJECT)) walk_kids_at(w, val, node, (int64_t)at);
    }
    w->full.len = me;
}

void jv_each(Arena *a, const Jv *v, const char *path, size_t n, bool paths, JvRowFn fn, void *ud) {
    StrBuf full;
    sb_init(&full);
    if (paths) sb_append(&full, path, n);
    const uint32_t step = v->t == JV_OBJECT ? 2 : 1;
    for (uint32_t i = 0; i < v->nk; i += step) {
        const Jv *kid = v->kids[i], *val = v->kids[i + step - 1];
        full.len = paths ? n : 0;
        if (paths && step == 2) put_step_key(&full, kid);
        else if (paths) sb_printf(&full, "[%u]", i);
        fn(ud, val, step == 2 ? jv_unescape(a, kid->s, kid->n) : v_int(i), 0, -1, full.buf, full.len, full.buf, paths ? n : 0);
    }
    sb_free(&full);
}

/* SQLite's json_tree top row shows the path only up to the longest prefix
 * (cut before a '.' or '[') whose node has v as its first member, else "$",
 * and reads the key from the rest of the path text. */
static size_t tree_top_path(Arena *a, Jv *root, const char *path, size_t n, const Jv *v) {
    size_t k = n;
    while (k > 1) {
        k--;
        if (path[k] != '.' && path[k] != '[') continue;
        Jv *c = NULL;
        if (find_rec(a, root, path + 1, path + k, &c) != JV_FOUND) continue;
        bool obj = c->t == JV_OBJECT;
        if ((obj || c->t == JV_ARRAY) && c->nk > (obj ? 1u : 0u) && c->kids[obj ? 1 : 0] == v) break;
    }
    return k;
}

static Value tree_top_key(Arena *a, const char *path, size_t n, size_t j) {
    size_t m = n - j;
    if (n <= 1 || m == 0) return v_null();
    if (path[j] == '[') { /* the digits after '[' (sqlite3Atoi64) */
        const char *p = path + j + 1, *e = path + n;
        while (p < e && *p == ' ') p++;
        bool neg = p < e && *p == '-';
        if (p < e && (*p == '-' || *p == '+')) p++;
        uint64_t x = 0;
        for (; p < e && *p >= '0' && *p <= '9'; p++) x = x > UINT64_MAX / 10 ? UINT64_MAX : x * 10 + (uint64_t)(*p - '0');
        if (neg) return v_int(x > (uint64_t)INT64_MAX ? INT64_MIN : -(int64_t)x);
        return v_int(x > (uint64_t)INT64_MAX ? INT64_MAX : (int64_t)x);
    }
    if (m >= 3 && path[j + 1] == '"') return v_text(arena_strndup(a, path + j + 2, m - 3), m - 3);
    return v_text(arena_strndup(a, path + j + 1, m - 1), m - 1);
}

JvRc jv_walk(Arena *a, Jv *root, const char *path, size_t n, bool tree, JvRowFn fn, void *ud) {
    if (!n || path[0] != '$') return JV_PATHERR;
    /* find the start node and its offset */
    const char *p = path + 1, *end = path + n;
    Jv *v = root;
    uint64_t id = 0, vid = 0; /* the row's id (an object member's label) and the node's own offset */
    while (p < end) {
        const char *next;
        uint64_t off = vid + hdr_size(payload_size(v));
        if (*p == '.') {
            PathKey k;
            if (!key_step(a, p, end, &k, &next)) return JV_PATHERR;
            if (v->t != JV_OBJECT) return JV_NOTFOUND;
            Jv *f = NULL;
            for (uint32_t i = 0; i + 1 < v->nk; i += 2) {
                if (key_eq(v->kids[i], &k)) {
                    f = v->kids[i + 1];
                    id = off;
                    vid = off + node_size(v->kids[i]);
                    break;
                }
                off += node_size(v->kids[i]) + node_size(v->kids[i + 1]);
            }
            if (!f) return JV_NOTFOUND;
            v = f;
        } else if (*p == '[') {
            if (v->t != JV_ARRAY) return JV_NOTFOUND;
            uint64_t ix;
            if (!index_step(p, end, v->nk, &ix, &next)) return JV_PATHERR;
            if (ix >= v->nk) return JV_NOTFOUND;
            for (uint64_t i = 0; i < ix; i++) off += node_size(v->kids[i]);
            id = vid = off;
            v = v->kids[ix];
        } else {
            return JV_PATHERR;
        }
        p = next;
    }
    Walk w = {a, fn, ud, {0}, tree};
    sb_init(&w.full);
    sb_append(&w.full, path, n);
    bool container = v->t == JV_ARRAY || v->t == JV_OBJECT;
    if (tree) {
        /* the top row: key and path as SQLite derives them from the path text (up to 3.54) */
        size_t plen = tree_top_path(a, root, path, n, v);
        fn(ud, v, tree_top_key(a, path, n, plen), (int64_t)id, -1, path, n, path, plen);
        if (container) walk_kids_at(&w, v, vid, (int64_t)id);
    } else if (container) {
        walk_kids_at(&w, v, vid, -1);
    } else {
        fn(ud, v, v_null(), (int64_t)id, -1, path, n, path, n);
    }
    sb_free(&w.full);
    return JV_FOUND;
}
