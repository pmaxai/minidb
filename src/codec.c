#include "codec.h"

#include <string.h>

enum { TAG_NULL = 0, TAG_INT, TAG_REAL, TAG_TEXT, TAG_BLOB, TAG_VECTOR };

void enc_u8(StrBuf *sb, uint8_t v) { sb_append(sb, (const char *)&v, 1); }

void enc_u32(StrBuf *sb, uint32_t v) {
    char b[4];
    for (int i = 0; i < 4; i++) b[i] = (char)(v >> (8 * i));
    sb_append(sb, b, 4);
}

void enc_i64(StrBuf *sb, int64_t v) {
    char b[8];
    for (int i = 0; i < 8; i++) b[i] = (char)((uint64_t)v >> (8 * i));
    sb_append(sb, b, 8);
}

void enc_str(StrBuf *sb, const char *s) {
    if (!s) {
        enc_u32(sb, UINT32_MAX);
        return;
    }
    size_t n = strlen(s);
    enc_u32(sb, (uint32_t)n);
    sb_append(sb, s, n);
}

/* (one store where the bytes are in this order already: the loops stayed
 * loops at -O2, 30 instructions a value of every row a commit encodes) */
static char *put_u32(char *p, uint32_t v) {
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    memcpy(p, &v, 4);
#else
    for (int i = 0; i < 4; i++) p[i] = (char)(v >> (8 * i));
#endif
    return p + 4;
}

static char *put_u64(char *p, uint64_t v) {
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    memcpy(p, &v, 8);
#else
    for (int i = 0; i < 8; i++) p[i] = (char)(v >> (8 * i));
#endif
    return p + 8;
}

size_t enc_value_size(Value v) {
    switch (v.type) {
    case VT_NULL: return 1;
    case VT_INT:
    case VT_REAL: return 9;
    case VT_TEXT:
    case VT_BLOB: return 5 + (size_t)v.n;
    case VT_VECTOR: return 5 + (size_t)v.n * 4;
    }
    return 1;
}

/* One reserve per value, bytes written in place (rows are encoded on
 * every insert and update: one sb_append per piece cost ~9% of a load). */
void enc_value(StrBuf *sb, Value v) {
    size_t n = v.type == VT_TEXT || v.type == VT_BLOB ? v.n : v.type == VT_VECTOR ? (size_t)v.n * 4 : 0;
    sb_reserve(sb, 9 + n);
    sb->len = (size_t)((char *)enc_value_at((uint8_t *)sb->buf + sb->len, v) - sb->buf);
    sb->buf[sb->len] = 0;
}

uint8_t *enc_value_at(uint8_t *at, Value v) {
    size_t n = v.type == VT_TEXT || v.type == VT_BLOB ? v.n : v.type == VT_VECTOR ? (size_t)v.n * 4 : 0;
    char *p = (char *)at;
    switch (v.type) {
    case VT_NULL: *p++ = TAG_NULL; break;
    case VT_INT:
        *p++ = TAG_INT;
        p = put_u64(p, (uint64_t)v.u.i);
        break;
    case VT_REAL: {
        uint64_t bits;
        memcpy(&bits, &v.u.r, 8);
        *p++ = TAG_REAL;
        p = put_u64(p, bits);
        break;
    }
    case VT_TEXT:
    case VT_BLOB:
        *p++ = v.type == VT_TEXT ? TAG_TEXT : TAG_BLOB;
        p = put_u32(p, v.n);
        if (n) memcpy(p, v.u.s, n);
        p += n;
        break;
    case VT_VECTOR:
        *p++ = TAG_VECTOR;
        p = put_u32(p, v.n);
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
        if (n) memcpy(p, v.u.v, n); /* already little-endian */
        p += n;
#else
        for (uint32_t i = 0; i < v.n; i++) {
            uint32_t bits;
            memcpy(&bits, &v.u.v[i], 4);
            p = put_u32(p, bits);
        }
#endif
        break;
    }
    return (uint8_t *)p;
}

static const uint8_t *take(Dec *d, size_t n) {
    if (!d->ok || (size_t)(d->end - d->p) < n) {
        d->ok = false;
        return NULL;
    }
    const uint8_t *p = d->p;
    d->p += n;
    return p;
}

uint8_t dec_u8(Dec *d) {
    const uint8_t *p = take(d, 1);
    return p ? p[0] : 0;
}

uint32_t dec_u32(Dec *d) {
    const uint8_t *p = take(d, 4);
    uint32_t v = 0;
    if (!p) return 0;
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    memcpy(&v, p, 4); /* the format is little-endian: one load */
#else
    for (int i = 0; i < 4; i++) v |= (uint32_t)p[i] << (8 * i);
#endif
    return v;
}

int64_t dec_i64(Dec *d) {
    const uint8_t *p = take(d, 8);
    uint64_t v = 0;
    if (!p) return 0;
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    memcpy(&v, p, 8);
#else
    for (int i = 0; i < 8; i++) v |= (uint64_t)p[i] << (8 * i);
#endif
    return (int64_t)v;
}

char *dec_str(Dec *d, Arena *a) {
    uint32_t n = dec_u32(d);
    if (!d->ok || n == UINT32_MAX) return NULL;
    const uint8_t *p = take(d, n);
    return p ? arena_strndup(a, (const char *)p, n) : NULL;
}

Value dec_value(Dec *d, Arena *a) {
    Value v = {0};
    uint8_t tag = dec_u8(d);
    switch (tag) {
    case TAG_NULL: break;
    case TAG_INT: v = v_int(dec_i64(d)); break;
    case TAG_REAL: {
        int64_t bits = dec_i64(d);
        double r;
        memcpy(&r, &bits, 8);
        v = v_real(r);
        break;
    }
    case TAG_TEXT:
    case TAG_BLOB: {
        bool text = tag == TAG_TEXT;
        uint32_t n = dec_u32(d);
        const uint8_t *p = take(d, n);
        if (!p) break;
        v.type = text ? VT_TEXT : VT_BLOB;
        v.n = n;
        v.u.s = (const char *)p;
        break;
    }
    case TAG_VECTOR: {
        uint32_t n = dec_u32(d);
        const uint8_t *p = take(d, (size_t)n * 4);
        if (!p) break;
        float *f = arena_alloc_raw(a, (size_t)n * 4 + 4);
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
        memcpy(f, p, (size_t)n * 4); /* the file is little-endian */
#else
        for (uint32_t i = 0; i < n; i++) {
            uint32_t bits = (uint32_t)p[4 * i] | (uint32_t)p[4 * i + 1] << 8 | (uint32_t)p[4 * i + 2] << 16 |
                            (uint32_t)p[4 * i + 3] << 24;
            memcpy(&f[i], &bits, 4);
        }
#endif
        v.type = VT_VECTOR;
        v.n = n;
        v.u.v = f;
        break;
    }
    default: d->ok = false;
    }
    return v;
}

void dec_skip(Dec *d) {
    switch (dec_u8(d)) {
    case TAG_NULL: break;
    case TAG_INT:
    case TAG_REAL: take(d, 8); break;
    case TAG_TEXT:
    case TAG_BLOB: take(d, dec_u32(d)); break;
    case TAG_VECTOR: take(d, (size_t)dec_u32(d) * 4); break;
    default: d->ok = false;
    }
}

const uint8_t *dec_vector_at(Dec *d, uint32_t *dims) {
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
    (void)d, (void)dims;
    return NULL; /* (dec_value turns the bytes) */
#else
    if (d->p >= d->end || *d->p != TAG_VECTOR) return NULL;
    d->p++;
    *dims = dec_u32(d);
    return take(d, (size_t)*dims * 4);
#endif
}
