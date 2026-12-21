/* --requests: JSON requests in, --json answers out (requests.h). */
#include "requests.h"

#include "arena.h"
#include "ast.h"
#include "error.h"
#include "hashmap.h"
#include "json.h"
#include "strbuf.h"
#include "util.h"
#include "value.h"

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* A prepared statement. */
typedef struct Prepared {
    char *sql;
    size_t len;
    long us; /* how long its last run took (-1: not run yet) */
} Prepared;

struct Req {
    Db *db;
    Output *out;
    Arena a;          /* one request's JSON tree and values */
    HashMap prepared; /* name → Prepared* */
    bool (*auth)(void *ud, const char *token, size_t n);
    void *auth_ud;
};

static void prepared_free(Prepared *p) {
    free(p->sql);
    free(p);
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

/* Runs a statement once per set of `many`, all or nothing: inside its own
 * transaction (or the open one, rolled back to a savepoint on failure);
 * the answer is the total of changes, or the first error. */
static void run_many(Req *r, const char *sql, size_t len, const JNode *many) {
    if (many->type != J_ARR) {
        req_error(r, "syntax_error", 0, "\"many\" is a list of value lists (or objects)", "many must be a list");
        return;
    }
    Params *sets = arena_alloc_raw(&r->a, sizeof(Params) * (many->len + 1));
    for (size_t i = 0; i < many->len; i++) {
        if (!build_params(r, many->items[i], &sets[i])) return;
    }
    Output scratch, ctl;
    out_init(&scratch, NULL, true);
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
    for (size_t i = 0; i < many->len && !failed; i++) {
        db_execute_params(r->db, sql, len, 1, 1, &sets[i], &scratch);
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

/* The statement of "sql" or of a prepared one, with "params" or "many". */
static void run_sql(Req *r, const char *sql, size_t len, const JNode *params, const JNode *many) {
    if (params && many) {
        req_error(r, "syntax_error", 0, "give either \"params\" (one run) or \"many\" (one run per set)",
                  "a request takes params or many, not both");
        return;
    }
    if (many) {
        run_many(r, sql, len, many);
        return;
    }
    Params p;
    if (params && params->type != J_NULL && !build_params(r, params, &p)) return;
    db_execute_params(r->db, sql, len, 1, 1, params && params->type != J_NULL ? &p : NULL, r->out);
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
        Prepared *p = xcalloc(1, sizeof *p);
        p->sql = xstrndup(sql->str, sql->len);
        p->len = sql->len;
        p->us = -1;
        hm_put(&r->prepared, name->str, name->len, p);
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
        long t0 = now_us();
        run_sql(r, p->sql, p->len, params, many);
        p->us = now_us() - t0;
        return;
    }
    if (!sql) {
        req_error(r, "syntax_error", 0, "a request has the keys sql, params, many, prepare, run or close",
                  "the request has no \"sql\", \"prepare\", \"run\" or \"close\"");
        return;
    }
    run_sql(r, sql->str, sql->len, params, many);
}

Req *requests_open(Db *db, Output *out) {
    Req *r = xcalloc(1, sizeof *r);
    r->db = db;
    r->out = out;
    arena_init(&r->a, 1 << 16);
    hm_init(&r->prepared, false);
    return r;
}

void requests_auth(Req *r, bool (*check)(void *ud, const char *token, size_t n), void *ud) {
    r->auth = check;
    r->auth_ud = ud;
}

void requests_close(Req *r) {
    size_t it = 0;
    const HmEntry *e;
    while (hm_next(&r->prepared, &it, &e)) prepared_free(e->value);
    hm_free(&r->prepared);
    arena_free(&r->a);
    free(r);
}

void requests_line(Req *r, const char *line, size_t n) {
    if (n && line[n - 1] == '\r') n--;
    handle(r, line, n);
    arena_reset(&r->a);
}

bool requests_quick(const Req *r, const char *line, size_t n) {
    static const char start[] = "{\"run\": \"";
    const size_t k = sizeof start - 1;
    if (n < k || memcmp(line, start, k) != 0) return false;
    const char *end = memchr(line + k, '"', n - k);
    void *p = NULL;
    if (!end || !hm_get(&r->prepared, line + k, (size_t)(end - line) - k, &p)) return false;
    return ((const Prepared *)p)->us >= 0 && ((const Prepared *)p)->us < 300;
}

void requests_run(Db *db, int fd, Output *out) {
    Req *r = requests_open(db, out);
    StrBuf buf;
    sb_init(&buf);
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
            db_idle(db);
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
        requests_line(r, line, n);
    }
    sb_free(&buf);
    requests_close(r);
}
