#include "vector.h"
#include "util.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static size_t skip_ws(const char *s, size_t n, size_t i) {
    while (i < n && (s[i] == ' ' || s[i] == '\t' || s[i] == '\n' || s[i] == '\r')) i++;
    return i;
}

bool vector_from_json(Arena *a, const char *s, size_t n, Value *out, DbError *err, uint32_t off) {
    size_t i = skip_ws(s, n, 0);
    if (i >= n || s[i] != '[') goto bad;
    i++;
    VEC(float) vals = {0};
    i = skip_ws(s, n, i);
    if (i < n && s[i] == ']') {
        i++;
    } else {
        for (;;) {
            i = skip_ws(s, n, i);
            char buf[64];
            size_t j = i;
            while (j < n && j - i < sizeof buf - 1 && strchr("+-0123456789.eE", s[j]) && s[j]) j++;
            if (j == i) {
                vec_free(&vals);
                goto bad;
            }
            memcpy(buf, s + i, j - i);
            buf[j - i] = 0;
            char *end;
            double d = strtod(buf, &end);
            if (*end || !isfinite(d)) {
                vec_free(&vals);
                goto bad;
            }
            vec_push(&vals, (float)d);
            i = skip_ws(s, n, j);
            if (i < n && s[i] == ',') {
                i++;
                continue;
            }
            if (i < n && s[i] == ']') {
                i++;
                break;
            }
            vec_free(&vals);
            goto bad;
        }
    }
    if (skip_ws(s, n, i) != n) {
        vec_free(&vals);
        goto bad;
    }
    float *f = arena_alloc_raw(a, sizeof(float) * (vals.len + 1));
    if (vals.len) memcpy(f, vals.items, sizeof(float) * vals.len);
    out->type = VT_VECTOR;
    out->n = (uint32_t)vals.len;
    out->u.v = f;
    vec_free(&vals);
    return true;
bad:
    db_error(err, "invalid_vector", off, "malformed vector: expected a JSON array of numbers");
    db_error_hint(err, "write vectors like '[0.1, 0.2, 0.3]'");
    return false;
}

void vector_to_json(StrBuf *sb, const float *v, uint32_t n) {
    sb_putc(sb, '[');
    for (uint32_t i = 0; i < n; i++) {
        if (i) sb_putc(sb, ',');
        char buf[32];
        for (int p = 1; p <= 9; p++) {
            snprintf(buf, sizeof buf, "%.*g", p, (double)v[i]);
            if ((float)strtod(buf, NULL) == v[i]) break;
        }
        sb_puts(sb, buf);
    }
    sb_putc(sb, ']');
}

double vec_dot_f64(const float *a, const float *b, uint32_t n) {
    double s = 0;
    for (uint32_t i = 0; i < n; i++) s += (double)a[i] * (double)b[i];
    return s;
}

double vec_l2_f64(const float *a, const float *b, uint32_t n) {
    double s = 0;
    for (uint32_t i = 0; i < n; i++) {
        double d = (double)a[i] - (double)b[i];
        s += d * d;
    }
    return sqrt(s);
}

bool vec_cosine_f64(const float *a, const float *b, uint32_t n, double *out) {
    double dot = 0, na = 0, nb = 0;
    for (uint32_t i = 0; i < n; i++) {
        dot += (double)a[i] * (double)b[i];
        na += (double)a[i] * (double)a[i];
        nb += (double)b[i] * (double)b[i];
    }
    if (na == 0 || nb == 0) return false;
    *out = 1.0 - dot / (sqrt(na) * sqrt(nb));
    return true;
}
