/* safetensors reader: see safetensors.h. */
#include "safetensors.h"

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include "arena.h"
#include "json.h"
#include "util.h"

static StDtype dtype_of(const char *s) {
    if (strcmp(s, "F32") == 0) return ST_F32;
    if (strcmp(s, "F16") == 0) return ST_F16;
    if (strcmp(s, "BF16") == 0) return ST_BF16;
    if (strcmp(s, "I64") == 0) return ST_I64;
    return ST_OTHER;
}

static size_t dtype_size(StDtype d) {
    switch (d) {
    case ST_F32: return 4;
    case ST_F16:
    case ST_BF16: return 2;
    case ST_I64: return 8;
    default: return 0;
    }
}

static bool read_header(SafeTensors *st, const JNode *root, size_t base, char *err, size_t errlen) {
    if (!root || root->type != J_OBJ) {
        snprintf(err, errlen, "header is not a JSON object");
        return false;
    }
    st->t = xcalloc(root->len ? root->len : 1, sizeof(StTensor));
    for (size_t i = 0; i < root->len; i++) {
        const JNode *v = root->items[i];
        if (strcmp(root->keys[i], "__metadata__") == 0) continue;
        const char *dt = json_str(v, "dtype", NULL);
        const JNode *shape = json_get(v, "shape");
        const JNode *offs = json_get(v, "data_offsets");
        if (!dt || !shape || shape->type != J_ARR || shape->len > 4 || !offs || offs->type != J_ARR ||
            offs->len != 2 || offs->items[0]->type != J_NUM || offs->items[1]->type != J_NUM) {
            snprintf(err, errlen, "bad entry for tensor %s", root->keys[i]);
            return false;
        }
        StTensor *t = &st->t[st->n];
        t->dtype = dtype_of(dt);
        t->ndim = (int)shape->len;
        t->count = 1;
        for (size_t d = 0; d < shape->len; d++) {
            double x = shape->items[d]->type == J_NUM ? shape->items[d]->num : -1;
            if (x < 0 || x > 1e12) {
                snprintf(err, errlen, "bad shape for tensor %s", root->keys[i]);
                return false;
            }
            t->shape[d] = (int64_t)x;
            t->count *= t->shape[d];
        }
        double b = offs->items[0]->num, e = offs->items[1]->num;
        size_t es = dtype_size(t->dtype);
        if (b < 0 || e < b || base + (size_t)e > st->size ||
            (es && (size_t)(e - b) != (size_t)t->count * es)) {
            snprintf(err, errlen, "tensor %s lies outside the file or has the wrong size", root->keys[i]);
            return false;
        }
        t->data = (const uint8_t *)st->map + base + (size_t)b;
        t->nbytes = (size_t)(e - b);
        t->name = xstrndup(root->keys[i], root->key_lens[i]);
        st->n++;
    }
    return true;
}

bool st_open(SafeTensors *st, const char *path, char *err, size_t errlen) {
    memset(st, 0, sizeof *st);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        snprintf(err, errlen, "cannot open %s", path);
        return false;
    }
    struct stat sb;
    if (fstat(fd, &sb) != 0 || sb.st_size < 8) {
        close(fd);
        snprintf(err, errlen, "%s is too small to be a safetensors file", path);
        return false;
    }
    st->size = (size_t)sb.st_size;
    st->map = mmap(NULL, st->size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (st->map == MAP_FAILED) {
        st->map = NULL;
        snprintf(err, errlen, "cannot map %s", path);
        return false;
    }
    const uint8_t *p = st->map;
    uint64_t hlen = 0;
    for (int i = 7; i >= 0; i--) hlen = hlen << 8 | p[i];
    if (hlen > st->size - 8) {
        snprintf(err, errlen, "%s: header length out of range", path);
        st_close(st);
        return false;
    }
    Arena a;
    arena_init(&a, 64 * 1024);
    JNode *root = json_parse(&a, (const char *)p + 8, (size_t)hlen, NULL);
    bool ok = read_header(st, root, 8 + (size_t)hlen, err, errlen);
    arena_free(&a);
    if (!ok) st_close(st);
    return ok;
}

void st_prefault(const SafeTensors *st, const void *data, size_t nbytes) {
#ifdef MADV_POPULATE_READ
    const long pg = sysconf(_SC_PAGESIZE);
    const uintptr_t base = (uintptr_t)st->map, a = (uintptr_t)data;
    if (!st->map || pg <= 0 || !nbytes || a < base || a + nbytes > base + st->size) return;
    const uintptr_t from = a - (a - base) % (uintptr_t)pg;
    madvise((void *)from, a + nbytes - from, MADV_POPULATE_READ);
#else
    (void)st, (void)data, (void)nbytes;
#endif
}

void st_close(SafeTensors *st) {
    for (size_t i = 0; i < st->n; i++) free(st->t[i].name);
    free(st->t);
    if (st->map) munmap(st->map, st->size);
    memset(st, 0, sizeof *st);
}

const StTensor *st_find(const SafeTensors *st, const char *name) {
    for (size_t i = 0; i < st->n; i++) {
        if (strcmp(st->t[i].name, name) == 0) return &st->t[i];
    }
    return NULL;
}

float f16_to_f32(uint16_t h) {
    uint32_t sign = (uint32_t)(h >> 15) << 31, exp = (h >> 10) & 0x1F, man = h & 0x3FF, bits;
    if (exp == 0) {
        if (man == 0) {
            bits = sign;
        } else { /* subnormal: normalize */
            int e = -1;
            do {
                man <<= 1;
                e++;
            } while (!(man & 0x400));
            bits = sign | (uint32_t)(127 - 15 - e) << 23 | (man & 0x3FF) << 13;
        }
    } else if (exp == 31) {
        bits = sign | 0x7F800000u | man << 13;
    } else {
        bits = sign | (exp + 127 - 15) << 23 | man << 13;
    }
    float f;
    memcpy(&f, &bits, 4);
    return f;
}

float bf16_to_f32(uint16_t h) {
    uint32_t bits = (uint32_t)h << 16;
    float f;
    memcpy(&f, &bits, 4);
    return f;
}

bool st_to_f32(const StTensor *t, float *out) {
    const uint8_t *d = t->data;
    switch (t->dtype) {
    case ST_F32: memcpy(out, d, (size_t)t->count * 4); return true;
    case ST_F16:
    case ST_BF16:
        for (int64_t i = 0; i < t->count; i++) {
            uint16_t h = (uint16_t)(d[2 * i] | d[2 * i + 1] << 8);
            out[i] = t->dtype == ST_F16 ? f16_to_f32(h) : bf16_to_f32(h);
        }
        return true;
    default: return false;
    }
}
