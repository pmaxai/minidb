/* JSON reader, f16/bf16 conversion, safetensors reading (a small file
 * written here), and bad safetensors headers failing safely. */
#include "json.h"
#include "safetensors.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures = 0;
#define CHECK(cond) \
    do { \
        if (!(cond)) { \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
            failures++; \
        } \
    } while (0)

/* An object of numbers with and without nodes says the same. */
static void test_json_ids(void) {
    static const struct { const char *text; int n; } t[] = {
        {"{\"m\": {\"vocab\": {\"a\": 1, \"b\\u00e9\\\"\" : 20,\"\":3 , \"longer than eight\" :999999999}, \"x\": 1}}", 4},
        {"{\"vocab\":{\"a\":0}}", 1},
        {"{\"vocab\": {}}", 0},                      /* the rest: a tree as ever, or refused as ever */
        {"{\"vocab\": {\"a\": 1.5, \"b\": 2}}", 0},
        {"{\"vocab\": {\"a\": 1, \"b\": -2}}", 0},
        {"{\"vocab\": {\"a\": 1, \"b\": 1234567890}}", 0},
        {"{\"vocab\": {\"a\": 1, \"b\": {\"vocab\": {\"c\": 3}}}}", 1},
        {"{\"vocab\": [1, 2]}", 0},
        {"{\"vocab\": {\"a\": 1,}}", -1},
        {"{\"vocab\": {\"a\": 1", -1},
        {"{\"vocab\": {\"a\": ", -1},
        {"{\"vocab\": {\"a", -1},
        {"{\"vocab\": {\"a\\", -1},
        {"{\"vocab\": {\"a\" 1}}", -1},
        {"{\"vocab\": {\"a\": 1} x}", -1},
    };
    for (size_t i = 0; i < sizeof t / sizeof *t; i++) {
        Arena a;
        arena_init(&a, 1024);
        const size_t len = strlen(t[i].text);
        char *text = malloc(len); /* (the end of the text is the end of the memory) */
        memcpy(text, t[i].text, len);
        JIds ids;
        const JNode *r = json_parse_ids(&a, text, len, "vocab", &ids), *whole = json_parse(&a, text, len, NULL);
        CHECK((r != NULL) == (t[i].n >= 0) && (r != NULL) == (whole != NULL));
        if (r) {
            CHECK((int)ids.n == t[i].n);
            const JNode *v = json_get(json_get(whole, "m") ? json_get(whole, "m") : whole, "vocab");
            const JNode *inner = json_get(json_get(v, "b"), "vocab");
            v = inner ? inner : v;
            for (size_t k = 0; k < ids.n; k++) {
                CHECK(v && v->len == ids.n && v->key_lens[k] == ids.v[k].len && memcmp(v->keys[k], ids.v[k].key, ids.v[k].len) == 0 &&
                      v->items[k]->num == ids.v[k].id);
            }
        }
        free(text);
        arena_free(&a);
    }
}

static void test_json(void) {
    Arena a;
    arena_init(&a, 4096);
    const char *src = "{\"a\": [1, -2.5e1, true, false, null], \"s\": \"x\\u00e9\\ud83d\\ude00\\n\\\"\","
                      " \"o\": {\"k\": \"v\"}, \"e\": {}, \"z\": []}";
    JNode *r = json_parse(&a, src, strlen(src), NULL);
    CHECK(r && r->type == J_OBJ && r->len == 5);
    const JNode *arr = json_get(r, "a");
    CHECK(arr && arr->type == J_ARR && arr->len == 5);
    CHECK(arr && arr->items[1]->num == -25.0 && arr->items[2]->b && !arr->items[3]->b);
    CHECK(arr && arr->items[4]->type == J_NULL);
    CHECK(strcmp(json_str(r, "s", ""), "x\xc3\xa9\xf0\x9f\x98\x80\n\"") == 0);
    CHECK(strcmp(json_str(json_get(r, "o"), "k", ""), "v") == 0);
    CHECK(json_get(r, "e")->len == 0 && json_get(r, "z")->len == 0);
    CHECK(json_num(r, "missing", 7) == 7);
    const char *bad[] = {"", "{", "[1,]", "{\"a\" 1}", "\"abc", "[1] x", "tru", "\"\\u12\"", "[--1]", "{\"a\":}"};
    for (size_t i = 0; i < sizeof bad / sizeof *bad; i++) {
        size_t off = 99;
        CHECK(json_parse(&a, bad[i], strlen(bad[i]), &off) == NULL);
    }
    char deep[1000];
    memset(deep, '[', sizeof deep);
    CHECK(json_parse(&a, deep, sizeof deep, NULL) == NULL);
    arena_free(&a);
}

static void test_halves(void) {
    CHECK(f16_to_f32(0x3C00) == 1.0f);
    CHECK(f16_to_f32(0xC000) == -2.0f);
    CHECK(f16_to_f32(0x0001) == ldexpf(1.0f, -24)); /* smallest subnormal */
    CHECK(f16_to_f32(0x03FF) == ldexpf(1023.0f, -24));
    CHECK(f16_to_f32(0x7BFF) == 65504.0f);
    CHECK(isinf(f16_to_f32(0x7C00)) && f16_to_f32(0x8000) == 0.0f);
    CHECK(bf16_to_f32(0x3F80) == 1.0f && bf16_to_f32(0xC0A0) == -5.0f);
}

static void write_file(const char *path, const char *header, const void *data, size_t n) {
    FILE *f = fopen(path, "wb");
    unsigned long long hl = strlen(header);
    unsigned char len[8];
    for (int i = 0; i < 8; i++) len[i] = (unsigned char)(hl >> (8 * i));
    fwrite(len, 1, 8, f);
    fwrite(header, 1, hl, f);
    if (n) fwrite(data, 1, n, f);
    fclose(f);
}

static void test_safetensors(void) {
    const char *path = "/tmp/minidb_test_model.safetensors";
    unsigned char data[16] = {0};
    float one = 1.0f, neg = -0.5f;
    memcpy(data, &one, 4);
    memcpy(data + 4, &neg, 4);
    data[8] = 0x00, data[9] = 0x3C;   /* f16 1.0 */
    data[10] = 0x00, data[11] = 0xC0; /* f16 -2.0 */
    data[12] = 0x80, data[13] = 0x3F; /* bf16 1.0 */
    data[14] = 0xA0, data[15] = 0xC0; /* bf16 -5.0 */
    write_file(path,
               "{\"__metadata__\":{\"format\":\"pt\"},\"w\":{\"dtype\":\"F32\",\"shape\":[1,2],\"data_offsets\":[0,8]},"
               "\"h\":{\"dtype\":\"F16\",\"shape\":[2],\"data_offsets\":[8,12]},"
               "\"b\":{\"dtype\":\"BF16\",\"shape\":[2],\"data_offsets\":[12,16]}}",
               data, sizeof data);
    SafeTensors st;
    char err[256];
    CHECK(st_open(&st, path, err, sizeof err));
    CHECK(st.n == 3);
    const StTensor *w = st_find(&st, "w"), *h = st_find(&st, "h"), *b = st_find(&st, "b");
    float out[2];
    CHECK(w && w->ndim == 2 && w->shape[1] == 2 && st_to_f32(w, out) && out[0] == 1.0f && out[1] == -0.5f);
    CHECK(h && st_to_f32(h, out) && out[0] == 1.0f && out[1] == -2.0f);
    CHECK(b && st_to_f32(b, out) && out[0] == 1.0f && out[1] == -5.0f);
    CHECK(st_find(&st, "nope") == NULL);
    st_close(&st);

    /* tensors past the end, wrong sizes, broken headers: errors, no crash */
    const char *bad[] = {
        "{\"w\":{\"dtype\":\"F32\",\"shape\":[4],\"data_offsets\":[0,16]}}",
        "{\"w\":{\"dtype\":\"F32\",\"shape\":[3],\"data_offsets\":[0,8]}}",
        "{\"w\":{\"dtype\":\"F32\",\"shape\":[2],\"data_offsets\":[8,0]}}",
        "{\"w\":{\"dtype\":\"F32\"}}",
        "[1, 2]",
        "{\"w\":",
    };
    for (size_t i = 0; i < sizeof bad / sizeof *bad; i++) {
        write_file(path, bad[i], data, 8);
        CHECK(!st_open(&st, path, err, sizeof err));
    }
    FILE *f = fopen(path, "wb");
    fwrite("\xff\xff\xff\xff\xff\xff\xff\x7f", 1, 8, f);
    fclose(f);
    CHECK(!st_open(&st, path, err, sizeof err));
    CHECK(!st_open(&st, "/nonexistent/x.safetensors", err, sizeof err));
    remove(path);
}

int main(void) {
    test_json();
    test_json_ids();
    test_halves();
    test_safetensors();
    return failures ? 1 : 0;
}
