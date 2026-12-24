/* --requests: JSON requests in, --json answers out (requests.h). */
#include "requests.h"

#include "arena.h"
#include "ast.h"
#include "error.h"
#include "hashmap.h"
#include "json.h"
#include "prep.h"
#include "strbuf.h"
#include "util.h"
#include "value.h"
#include "vector.h"

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* A prepared statement, or a text with parameters seen before. */
typedef struct Prepared {
    char *sql;
    size_t len;
    Prep *prep;  /* kept parsed from the first run on; NULL: parsed at each run */
    bool tried;
    long us;     /* how long its last run took (-1: not run or not timed) */
} Prepared;

enum { TEXTS_MAX = 256 };

struct Req {
    Db *db;
    Output *out;
    Arena a;          /* one request's JSON tree and values */
    HashMap prepared; /* name → Prepared* */
    HashMap texts;    /* statement text → Prepared*: sent with parameters without preparing it */
    bool timed;       /* somebody asks requests_quick */
    bool (*auth)(void *ud, const char *token, size_t n);
    void *auth_ud;
};

static Prepared *prepared_new(const char *sql, size_t len) {
    Prepared *p = xcalloc(1, sizeof *p);
    p->sql = xstrndup(sql, len);
    p->len = len;
    p->us = -1;
    return p;
}

static void prepared_free(Prepared *p) {
    prep_free(p->prep);
    free(p->sql);
    free(p);
}

static void prepared_free_all(HashMap *m) {
    size_t it = 0;
    const HmEntry *e;
    while (hm_next(m, &it, &e)) prepared_free(e->value);
    hm_free(m);
}

static Prep *kept(Prepared *p) {
    if (!p) return NULL;
    if (!p->tried) p->prep = prep_new(p->sql, p->len);
    p->tried = true;
    return p->prep;
}

/* The entry of a text with parameters: from its second time on, or now. */
static Prepared *known_text(Req *r, const char *sql, size_t len, bool now) {
    void *v = NULL;
    if (hm_get(&r->texts, sql, len, &v)) return v;
    if (len > 10000) return NULL;
    if (r->texts.len >= TEXTS_MAX) {
        prepared_free_all(&r->texts);
        hm_init(&r->texts, false);
    }
    Prepared *p = prepared_new(sql, len);
    hm_put(&r->texts, sql, len, p);
    return now ? p : NULL;
}

static long now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long)(ts.tv_sec % 1000000) * 1000000 + ts.tv_nsec / 1000;
}

/* An answer for a request that is not a valid request. */
static void req_error(Req *r, const char *code, size_t off, const char *hint, const char *fmt, ...)
    __attribute__((format(printf, 5, 6)));
static void req_error(Req *r, const char *code, size_t off, const char *hint, const char *fmt, ...) {
    DbError e = {0};
    char msg[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    db_error(&e, code, 0, "%s", msg);
    if (hint) db_error_hint(&e, "%s", hint);
    out_discard(r->out);
    out_error(r->out, &e, 1, (int)off + 1);
    out_flush(r->out);
}

void requests_refuse(Output *out, const char *code, const char *message, const char *hint) {
    DbError e = {0};
    db_error(&e, code, 0, "%s", message);
    db_error_hint(&e, "%s", hint);
    out_discard(out);
    out_error(out, &e, 1, 1);
    out_flush(out);
}

static int hexval(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* A JSON value as an SQL value (numbers as SQLite reads them: an
 * integer if written without '.' or exponent and in range, else a real);
 * false for anything else. */
static bool json_value(Arena *a, const JNode *j, Value *out) {
    switch (j->type) {
    case J_NULL: *out = v_null(); return true;
    case J_BOOL: *out = v_int(j->b ? 1 : 0); return true;
    case J_STR:
        if (j->len > MAX_TEXT_BYTES) return false;
        *out = v_text(j->str, (uint32_t)j->len);
        return true;
    case J_NUM: {
        bool integral = j->raw && j->raw_len < 24;
        for (size_t i = 0; integral && i < j->raw_len; i++) {
            char c = j->raw[i];
            if (c == '.' || c == 'e' || c == 'E') integral = false;
        }
        if (integral) {
            bool whole;
            Value v = text_to_number(j->raw, j->raw_len, &whole);
            if (whole && v.type == VT_INT) {
                *out = v;
                return true;
            }
        }
        *out = v_real(j->num);
        return true;
    }
    case J_OBJ:
        if (j->len != 1) return false;
        if (strcmp(j->keys[0], "blob") == 0 && j->items[0]->type == J_STR && j->items[0]->len % 2 == 0) {
            const JNode *h = j->items[0];
            char *b = arena_alloc_raw(a, h->len / 2 + 1);
            for (size_t i = 0; i < h->len; i += 2) {
                int hi = hexval(h->str[i]), lo = hexval(h->str[i + 1]);
                if (hi < 0 || lo < 0) return false;
                b[i / 2] = (char)(hi << 4 | lo);
            }
            *out = v_blob(b, (uint32_t)(h->len / 2));
            return true;
        }
        if (strcmp(j->keys[0], "vector") == 0 && j->items[0]->type == J_ARR && j->items[0]->len > 0 &&
            j->items[0]->len <= 65536) {
            const JNode *arr = j->items[0];
            float *v = arena_alloc_raw(a, sizeof(float) * arr->len);
            for (size_t i = 0; i < arr->len; i++) {
                if (arr->items[i]->type != J_NUM) return false;
                v[i] = (float)arr->items[i]->num;
            }
            Value x = {.type = VT_VECTOR, .n = (uint32_t)arr->len};
            x.u.v = v;
            *out = x;
            return true;
        }
        return false;
    default: return false;
    }
}

static const char VALUE_HINT[] =
    "a value is a number, a string, null, true/false, {\"blob\": \"hex\"} or {\"vector\": [numbers]}";

/* "params" (a list or an object) → Params; false after answering an error. */
static bool build_params(Req *r, const JNode *pj, Params *p) {
    memset(p, 0, sizeof *p);
    if (pj->type != J_ARR && pj->type != J_OBJ) {
        req_error(r, "syntax_error", 0, "expected a list for ?, ?NNN or an object for :name",
                  "params must be a list or an object");
        return false;
    }
    if (pj->len > 32766) {
        req_error(r, "too_complex", 0, "at most 32766 values per statement", "too many parameter values");
        return false;
    }
    Value *vals = arena_alloc_raw(&r->a, sizeof(Value) * (pj->len + 1));
    for (size_t i = 0; i < pj->len; i++) {
        if (!json_value(&r->a, pj->items[i], &vals[i])) {
            if (pj->type == J_OBJ) {
                req_error(r, "syntax_error", 0, VALUE_HINT, "params: the value of \"%s\" is not a value", pj->keys[i]);
            } else {
                req_error(r, "syntax_error", 0, VALUE_HINT, "params: value %zu is not a value", i + 1);
            }
            return false;
        }
    }
    p->vals = vals;
    p->n = (int)pj->len;
    if (pj->type == J_OBJ) {
        const char **names = arena_alloc_raw(&r->a, sizeof(char *) * (pj->len + 1));
        uint32_t *lens = arena_alloc_raw(&r->a, sizeof(uint32_t) * (pj->len + 1));
        for (size_t i = 0; i < pj->len; i++) {
            names[i] = pj->keys[i];
            lens[i] = (uint32_t)pj->key_lens[i];
        }
        p->names = names;
        p->name_lens = lens;
    }
    return true;
}

/* Runs a statement once per set of values, all or nothing: inside its own
 * transaction (or the open one, rolled back to a savepoint on failure);
 * the answer is the total of changes, or the first error. */
static void run_sets(Req *r, Prep *prep, const char *sql, size_t len, const Params *sets, size_t n) {
    Output scratch, ctl;
    out_init(&scratch, NULL, true);
    if (prep && n > 1 && n < 1 << 30 &&
        (db_execute_rows(r->db, prep, sql, len, sets, (int)n, &scratch) ||
         (scratch.failed && (!strcmp(scratch.code, "database_busy") || !strcmp(scratch.code, "write_conflict"))))) {
        out_take(r->out, &scratch);
        out_flush(r->out);
        out_free(&scratch);
        return;
    }
    out_init(&ctl, NULL, true);
    bool own = !db_in_transaction(r->db);
    static const char begin[] = "BEGIN", commit[] = "COMMIT", rollback[] = "ROLLBACK";
    static const char sp[] = "SAVEPOINT minidb_many", rel[] = "RELEASE minidb_many",
                      rb_to[] = "ROLLBACK TO minidb_many";
    if (own) db_execute(r->db, begin, sizeof begin - 1, 1, 1, &ctl);
    else db_execute(r->db, sp, sizeof sp - 1, 1, 1, &ctl);
    if (ctl.failed) {
        out_take(r->out, &ctl);
        out_flush(r->out);
        out_free(&scratch);
        out_free(&ctl);
        return;
    }
    long long total = 0;
    bool failed = false;
    for (size_t i = 0; i < n && !failed; i++) {
        db_execute_prep(r->db, prep, sql, len, &sets[i], &scratch);
        if (scratch.failed) failed = true;
        else total += scratch.changes;
    }
    if (failed) {
        if (own) {
            if (db_in_transaction(r->db)) db_execute(r->db, rollback, sizeof rollback - 1, 1, 1, &ctl);
        } else {
            db_execute(r->db, rb_to, sizeof rb_to - 1, 1, 1, &ctl);
            db_execute(r->db, rel, sizeof rel - 1, 1, 1, &ctl);
        }
        out_take(r->out, &scratch);
    } else {
        if (own) db_execute(r->db, commit, sizeof commit - 1, 1, 1, &ctl);
        else db_execute(r->db, rel, sizeof rel - 1, 1, 1, &ctl);
        if (ctl.failed) out_take(r->out, &ctl);
        else out_changes(r->out, total);
    }
    out_flush(r->out);
    out_free(&scratch);
    out_free(&ctl);
}

static void run_many(Req *r, Prep *prep, const char *sql, size_t len, const JNode *many) {
    if (many->type != J_ARR) {
        req_error(r, "syntax_error", 0, "\"many\" is a list of value lists (or objects)", "many must be a list");
        return;
    }
    Params *sets = arena_alloc_raw(&r->a, sizeof(Params) * (many->len + 1));
    for (size_t i = 0; i < many->len; i++) {
        if (!build_params(r, many->items[i], &sets[i])) return;
    }
    run_sets(r, prep, sql, len, sets, many->len);
}

/* The statement of "sql" or of a prepared one (p), with "params" or "many". */
static void run_sql(Req *r, Prepared *pd, const char *sql, size_t len, const JNode *params, const JNode *many) {
    if (params && many) {
        req_error(r, "syntax_error", 0, "give either \"params\" (one run) or \"many\" (one run per set)",
                  "a request takes params or many, not both");
        return;
    }
    if (!pd && (many || (params && params->len))) pd = known_text(r, sql, len, many != NULL);
    if (many) {
        run_many(r, kept(pd), sql, len, many);
        return;
    }
    Params p;
    if (params && params->type != J_NULL && !build_params(r, params, &p)) return;
    db_may_defer(r->db);
    db_execute_prep(r->db, kept(pd), sql, len, params && params->type != J_NULL ? &p : NULL, r->out);
}

static const char *const KEYS[] = {"sql", "params", "many", "prepare", "run", "close", "auth"};

static void prepared_list_hint(Req *r, StrBuf *sb) {
    sb_puts(sb, "prepare it first with {\"prepare\": name, \"sql\": ...}");
    size_t it = 0, k = 0;
    const HmEntry *e;
    while (hm_next(&r->prepared, &it, &e)) {
        sb_puts(sb, k++ ? ", " : "; prepared statements: ");
        sb_append(sb, e->key, e->keylen);
    }
}

static void handle(Req *r, const char *line, size_t n) {
    size_t eoff = 0;
    JNode *root = json_parse(&r->a, line, n, &eoff);
    if (!root || root->type != J_OBJ) {
        req_error(r, "syntax_error", root ? 0 : eoff,
                  "expected one JSON object per line, such as {\"sql\": \"SELECT 1\"}",
                  root ? "a request must be a JSON object" : "the request is not valid JSON");
        return;
    }
    for (size_t i = 0; i < root->len; i++) {
        bool known = false;
        for (size_t k = 0; k < sizeof KEYS / sizeof KEYS[0]; k++) known = known || strcmp(root->keys[i], KEYS[k]) == 0;
        if (!known) {
            req_error(r, "syntax_error", 0, "a request has the keys sql, params, many, prepare, run or close",
                      "unknown key in the request: \"%s\"", root->keys[i]);
            return;
        }
    }
    const JNode *auth = json_get(root, "auth");
    if (auth) {
        if (r->auth && (auth->type != J_STR || !r->auth(r->auth_ud, auth->str, auth->len))) {
            requests_refuse(r->out, "not_authorized", "the token is wrong",
                            "send {\"auth\": \"<token>\"} with the server's MINIDB_TOKEN");
            return;
        }
        out_ok(r->out);
        out_flush(r->out);
        return;
    }
    const JNode *sql = json_get(root, "sql"), *params = json_get(root, "params"), *many = json_get(root, "many");
    const JNode *prep = json_get(root, "prepare"), *run = json_get(root, "run"), *close = json_get(root, "close");
    int kinds = (prep != NULL) + (run != NULL) + (close != NULL);
    if (kinds > 1 || (sql && (run || close)) || ((params || many) && (prep || close))) {
        req_error(r, "syntax_error", 0, "one of: {\"sql\", \"params\"|\"many\"}, {\"prepare\", \"sql\"}, "
                                        "{\"run\", \"params\"|\"many\"}, {\"close\"}",
                  "the request mixes keys of different kinds");
        return;
    }
    if (sql && sql->type != J_STR) {
        req_error(r, "syntax_error", 0, "\"sql\" holds the statement as a string", "sql must be a string");
        return;
    }
    const JNode *name = prep ? prep : run ? run : close;
    if (name && (name->type != J_STR || name->len == 0)) {
        req_error(r, "syntax_error", 0, "the name of a prepared statement is a non-empty string",
                  "the statement name must be a string");
        return;
    }
    if (prep) {
        if (!sql) {
            req_error(r, "syntax_error", 0, "{\"prepare\": name, \"sql\": statement}", "prepare needs \"sql\"");
            return;
        }
        db_prepare_check(r->db, sql->str, sql->len, r->out);
        if (r->out->failed) return;
        void *old = NULL;
        if (hm_remove(&r->prepared, name->str, name->len, &old)) prepared_free(old);
        hm_put(&r->prepared, name->str, name->len, prepared_new(sql->str, sql->len));
        return;
    }
    if (run || close) {
        void *v = NULL;
        if (!hm_get(&r->prepared, name->str, name->len, &v)) {
            StrBuf sb;
            sb_init(&sb);
            prepared_list_hint(r, &sb);
            req_error(r, "syntax_error", 0, sb.buf, "no prepared statement named \"%s\"", name->str);
            sb_free(&sb);
            return;
        }
        if (close) {
            hm_remove(&r->prepared, name->str, name->len, &v);
            prepared_free(v);
            out_ok(r->out);
            out_flush(r->out);
            return;
        }
        Prepared *p = v;
        run_sql(r, p, p->sql, p->len, params, many);
        p->us = -1;
        return;
    }
    if (!sql) {
        req_error(r, "syntax_error", 0, "a request has the keys sql, params, many, prepare, run or close",
                  "the request has no \"sql\", \"prepare\", \"run\" or \"close\"");
        return;
    }
    run_sql(r, NULL, sql->str, sql->len, params, many);
}

Req *requests_open(Db *db, Output *out) {
    Req *r = xcalloc(1, sizeof *r);
    r->db = db;
    r->out = out;
    arena_init(&r->a, 1 << 16);
    hm_init(&r->prepared, false);
    hm_init(&r->texts, false);
    return r;
}

void requests_auth(Req *r, bool (*check)(void *ud, const char *token, size_t n), void *ud) {
    r->auth = check;
    r->auth_ud = ud;
}

void requests_close(Req *r) {
    prepared_free_all(&r->prepared);
    prepared_free_all(&r->texts);
    arena_free(&r->a);
    free(r);
}

/* ---- the usual shapes, without a JSON tree ----
 *
 * {"run": "name"[, "params": [values]]} and {"sql": "text"[, "params":
 * [values]]}, strings of printable ASCII without escapes. Everything
 * else, and every mistake, is left to handle. */

typedef struct Cur {
    const char *p, *end;
} Cur;

static void ws(Cur *c) {
    while (c->p < c->end && (*c->p == ' ' || *c->p == '\t')) c->p++;
}

static bool eat(Cur *c, char ch) {
    ws(c);
    if (c->p >= c->end || *c->p != ch) return false;
    c->p++;
    return true;
}

static bool plain_string(Cur *c, const char **s, size_t *n) {
    if (!eat(c, '"')) return false;
    const char *p = c->p;
    while (p < c->end && *p != '"' && *p != '\\' && *p >= 0x20 && *p < 0x7F) p++;
    if (p >= c->end || *p != '"') return false;
    *s = c->p;
    *n = (size_t)(p - c->p);
    c->p = p + 1;
    return true;
}

/* A number as handle would read it (json.c, json_value). */
static bool plain_number(Cur *c, Value *v) {
    const char *s = c->p;
    if (s >= c->end || !(*s == '-' || (*s >= '0' && *s <= '9'))) return false;
    const char *e = s;
    bool real = false;
    for (; e < c->end && (*e == '+' || *e == '-' || *e == '.' || (*e >= '0' && *e <= '9') || *e == 'e' || *e == 'E'); e++) {
        real |= *e == '.' || *e == 'e' || *e == 'E';
    }
    size_t n = (size_t)(e - s);
    if (n >= 24) return false;
    if (real) {
        double d;
        if (parse_double(s, n, &d) != n) return false;
        *v = v_real(d);
    } else {
        bool whole;
        *v = text_to_number(s, n, &whole);
        if (!whole || v->type != VT_INT) return false;
    }
    c->p = e;
    return true;
}

static bool plain_word(Cur *c, const char *w) {
    size_t n = strlen(w);
    if ((size_t)(c->end - c->p) < n || memcmp(c->p, w, n) != 0) return false;
    c->p += n;
    return true;
}

/* {"vector": [numbers]}, after its brace */
static bool plain_vector(Req *r, Cur *c, Value *v) {
    const char *k = NULL;
    size_t kn = 0;
    if (!plain_string(c, &k, &kn) || kn != 6 || memcmp(k, "vector", 6) != 0 || !eat(c, ':') || !eat(c, '[')) return false;
    size_t cap = 1;
    for (const char *q = c->p; q < c->end && *q != ']'; q++) cap += *q == ',';
    if (cap > 65536) return false;
    float *f = arena_alloc_raw(&r->a, sizeof(float) * cap);
    size_t n = 0;
    do {
        ws(c);
        const char *s = c->p;
        double d;
        /* (the JSON reader takes the same characters, up to 63 of them) */
        size_t room = (size_t)(c->end - s) < 64 ? (size_t)(c->end - s) : 64;
        if (!room || !(*s == '-' || (*s >= '0' && *s <= '9'))) return false;
        size_t m = decimal_quick(s, room, &d);
        if (!m) m = parse_double(s, room, &d);
        if (!m || m >= 40 || n == cap) return false;
        c->p += m;
        ws(c);
        if (c->p >= c->end || (*c->p != ',' && *c->p != ']')) return false;
        f[n++] = (float)d;
    } while (eat(c, ','));
    if (!eat(c, ']') || !eat(c, '}')) return false;
    *v = (Value){.type = VT_VECTOR, .n = (uint32_t)n};
    v->u.v = f;
    return true;
}

static bool plain_value(Req *r, Cur *c, Value *v) {
    ws(c);
    if (c->p >= c->end) return false;
    const char *s = NULL;
    size_t n = 0;
    switch (*c->p) {
    case '"':
        if (!plain_string(c, &s, &n) || n > MAX_TEXT_BYTES) return false;
        *v = v_text(s, (uint32_t)n);
        return true;
    case 'n': *v = v_null(); return plain_word(c, "null");
    case 't': *v = v_int(1); return plain_word(c, "true");
    case 'f': *v = v_int(0); return plain_word(c, "false");
    case '{': c->p++; return plain_vector(r, c, v);
    default: return plain_number(c, v);
    }
}

/* [value, …] */
static bool plain_list(Req *r, Cur *c, Params *pv) {
    *pv = (Params){0};
    if (!eat(c, '[')) return false;
    int cap = 0;
    Value *vals = NULL;
    if (!eat(c, ']')) {
        do {
            if (pv->n == cap) {
                if (cap >= 32766 / 2) return false;
                int more = cap ? cap * 2 : 4;
                vals = arena_realloc(&r->a, vals, sizeof(Value) * (size_t)cap, sizeof(Value) * (size_t)more);
                cap = more;
            }
            if (!plain_value(r, c, &vals[pv->n])) return false;
            pv->n++;
        } while (eat(c, ','));
        if (!eat(c, ']')) return false;
    }
    pv->vals = vals ? vals : arena_alloc(&r->a, sizeof(Value));
    return true;
}

static bool usual(Req *r, const char *line, size_t len) {
    Cur c = {line, line + len};
    const char *key = NULL, *name = NULL;
    size_t kn = 0, nn = 0;
    if (!eat(&c, '{') || !plain_string(&c, &key, &kn) || kn != 3 || !eat(&c, ':') || !plain_string(&c, &name, &nn)) {
        return false;
    }
    bool run = memcmp(key, "run", 3) == 0;
    if (!run && memcmp(key, "sql", 3) != 0) return false;
    Params one;
    VEC(Params) sets = {0};
    bool params = false, many = false, ok = true;
    if (eat(&c, ',')) {
        if (!plain_string(&c, &key, &kn) || !eat(&c, ':')) return false;
        params = kn == 6 && memcmp(key, "params", 6) == 0;
        many = kn == 4 && memcmp(key, "many", 4) == 0;
        if (params) ok = plain_list(r, &c, &one);
        else if (!many || !eat(&c, '[')) return false;
        if (many && !eat(&c, ']')) {
            do {
                ok = plain_list(r, &c, &one);
                vec_push(&sets, one);
            } while (ok && eat(&c, ','));
            ok = ok && eat(&c, ']');
        }
    }
    ok = ok && eat(&c, '}');
    ws(&c);
    Prepared *p = NULL;
    if (!ok || c.p != c.end || (run && !nn)) goto other;
    if (run) {
        void *v = NULL;
        if (!hm_get(&r->prepared, name, nn, &v)) goto other;
        p = v;
        name = p->sql;
        nn = p->len;
    } else if (many || (params && one.n)) {
        p = known_text(r, name, nn, many);
    }
    long t0 = r->timed && run ? now_us() : 0;
    if (many) {
        run_sets(r, kept(p), name, nn, sets.items, sets.len);
    } else {
        db_may_defer(r->db);
        db_execute_prep(r->db, kept(p), name, nn, params ? &one : NULL, r->out);
    }
    if (r->timed && run) p->us = now_us() - t0;
    vec_free(&sets);
    return true;
other:
    vec_free(&sets);
    return false;
}

void requests_line(Req *r, const char *line, size_t n) {
    if (n && line[n - 1] == '\r') n--;
    if (!usual(r, line, n)) handle(r, line, n);
    arena_reset(&r->a);
}

bool requests_quick(Req *r, const char *line, size_t n) {
    r->timed = true;
    static const char start[] = "{\"run\": \"";
    const size_t k = sizeof start - 1;
    if (n < k || memcmp(line, start, k) != 0) return false;
    const char *end = memchr(line + k, '"', n - k);
    void *p = NULL;
    if (!end || !hm_get(&r->prepared, line + k, (size_t)(end - line) - k, &p)) return false;
    return ((const Prepared *)p)->us >= 0 && ((const Prepared *)p)->us < 300;
}

typedef struct Lines {
    const StrBuf *buf;
    size_t start; /* of the line after the one that runs */
    int fd;
} Lines;

static InputLeft lines_left(void *ud) {
    const Lines *l = ud;
    return l->start < l->buf->len ? INPUT_COMING : input_left(l->fd);
}

void requests_run(Db *db, int fd, Output *out) {
    Req *r = requests_open(db, out);
    out->lazy = true;
    StrBuf buf;
    sb_init(&buf);
    Lines lines = {&buf, 0, fd};
    db_set_left(db, lines_left, &lines);
    size_t start = 0, seen = 0; /* no newline in buf[start .. seen) */
    bool eof = false;
    while (!eof || start < buf.len) {
        if (seen < start) seen = start;
        char *nl = seen < buf.len ? memchr(buf.buf + seen, '\n', buf.len - seen) : NULL;
        if (!nl && !eof) {
            seen = buf.len;
            if (start > 0) { /* keep only the unfinished line */
                memmove(buf.buf, buf.buf + start, buf.len - start);
                buf.len -= start;
                seen -= start;
                start = 0;
            }
            sb_reserve(&buf, 1 << 16);
            out_sync(out);
            db_idle(db, fd);
            ssize_t got = read(fd, buf.buf + buf.len, 1 << 16);
            if (got < 0 && errno == EINTR) continue;
            if (got <= 0) eof = true;
            else buf.len += (size_t)got;
            continue;
        }
        size_t end = nl ? (size_t)(nl - buf.buf) : buf.len;
        const char *line = buf.buf + start;
        size_t n = end - start;
        start = nl ? end + 1 : buf.len;
        size_t i = 0;
        while (i < n && (line[i] == ' ' || line[i] == '\t' || line[i] == '\r')) i++;
        if (i == n && !nl) break; /* (only spaces after the last newline) */
        lines.start = start;
        out_next(out, start < buf.len && memchr(buf.buf + start, '\n', buf.len - start));
        requests_line(r, line, n);
    }
    out_sync(out);
    db_done(db);
    db_set_left(db, NULL, NULL);
    sb_free(&buf);
    requests_close(r);
}
