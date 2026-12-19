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

void enc_value(StrBuf *sb, Value v) {
    switch (v.type) {
    case VT_NULL: enc_u8(sb, TAG_NULL); break;
    case VT_INT:
        enc_u8(sb, TAG_INT);
        enc_i64(sb, v.u.i);
        break;
    case VT_REAL: {
        int64_t bits;
        memcpy(&bits, &v.u.r, 8);
        enc_u8(sb, TAG_REAL);
        enc_i64(sb, bits);
        break;
    }
    case VT_TEXT:
    case VT_BLOB:
        enc_u8(sb, v.type == VT_TEXT ? TAG_TEXT : TAG_BLOB);
        enc_u32(sb, v.n);
        sb_append(sb, v.u.s, v.n);
        break;
    case VT_VECTOR:
        enc_u8(sb, TAG_VECTOR);
        enc_u32(sb, v.n);
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
        sb_append(sb, (const char *)v.u.v, (size_t)v.n * 4); /* already little-endian */
#else
        for (uint32_t i = 0; i < v.n; i++) {
            uint32_t bits;
            memcpy(&bits, &v.u.v[i], 4);
            enc_u32(sb, bits);
        }
#endif
        break;
    }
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
