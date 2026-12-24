/* fts5 virtual tables: argument parsing as SQLite's fts5_config.c (words
 * are barewords or '…' "…" `…` […] quoted), columns, options. */
#include "fts.h"
#include "fts_index.h"

#include <stdio.h>
#include <string.h>

#include "strbuf.h"
#include "util.h"
#include "value.h"

static char *dupstr(const char *s) { return xstrndup(s, strlen(s)); }

static bool is_space(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f'; }

static bool is_bare(unsigned char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' ||
           c >= 0x80;
}

static const char *skip_space(const char *p, const char *e) {
    while (p < e && is_space(*p)) p++;
    return p;
}

/* One word at p (after spaces): a malloc'd, dequoted copy in *out. NULL
 * when there is no word or a quote is not closed. */
static const char *gobble_word(const char *p, const char *e, char **out) {
    *out = NULL;
    p = skip_space(p, e);
    if (p >= e) return NULL;
    char q = *p;
    if (q == '\'' || q == '"' || q == '`' || q == '[') {
        char close = q == '[' ? ']' : q;
        StrBuf b;
        sb_init(&b);
        const char *s = p + 1;
        for (;;) {
            if (s >= e) {
                sb_free(&b);
                return NULL;
            }
            if (*s == close) {
                if (close != ']' && s + 1 < e && s[1] == close) {
                    sb_putc(&b, close);
                    s += 2;
                    continue;
                }
                s++;
                break;
            }
            sb_putc(&b, *s++);
        }
        *out = sb_take(&b);
        return s;
    }
    const char *s = p;
    while (s < e && is_bare((unsigned char)*s)) s++;
    if (s == p) return NULL;
    *out = xstrndup(p, (size_t)(s - p));
    return s;
}

static bool arg_error(DbError *err, uint32_t off, const char *msg, const char *arg) {
    db_error(err, "syntax_error", off, msg, arg);
    db_error_hint(err, "fts5 arguments are column names (optionally UNINDEXED) and options "
                       "tokenize = '…', prefix = '…', content = 'table', content_rowid = 'column'");
    return false;
}

static void free_words(char **w, int n) {
    for (int i = 0; i < n; i++) free(w[i]);
    free(w);
}

/* tokenize = '<name> <option> <value> …' */
static bool set_tokenizer(FtsTable *f, const char *val, uint32_t off, DbError *err) {
    const char *p = val, *e = val + strlen(val);
    VEC(char *) words = {0};
    for (;;) {
        p = skip_space(p, e);
        if (p >= e) break;
        char *w;
        p = gobble_word(p, e, &w);
        if (!p) {
            for (size_t i = 0; i < words.len; i++) free(words.items[i]);
            vec_free(&words);
            return arg_error(err, off, "parse error in tokenize directive: %s", val);
        }
        vec_push(&words, w);
    }
    if (words.len == 0) vec_push(&words, dupstr("unicode61"));
    int unknown = 0;
    char msg[256] = "";
    FtsTokenizer *t = fts_tokenizer_new((const char *const *)words.items, (int)words.len, &unknown, msg,
                                        sizeof msg);
    if (!t) {
        if (unknown) {
            db_error(err, "no_such_tokenizer", off, "no such tokenizer: %s", words.items[0]);
            db_error_hint(err, "available tokenizers: %s", fts_tokenizer_names());
        } else {
            db_error(err, "syntax_error", off, "error in tokenizer constructor: %s", msg);
            db_error_hint(err, "check the options of tokenizer %s", words.items[0]);
        }
        for (size_t i = 0; i < words.len; i++) free(words.items[i]);
        vec_free(&words);
        return false;
    }
    f->tok = t;
    f->tok_argv = words.items;
    f->tok_argc = (int)words.len;
    return true;
}

/* prefix = '2 3' or '2,3': lengths 1..999 (accepted; prefix queries
 * do not need them). */
static bool check_prefix(const char *val, uint32_t off, DbError *err) {
    const char *p = val;
    bool any = false;
    for (;;) {
        while (*p == ' ' || *p == ',') p++;
        if (!*p) break;
        if (*p < '0' || *p > '9') return arg_error(err, off, "malformed prefix=... directive%s", "");
        long n = 0;
        while (*p >= '0' && *p <= '9' && n < 100000) n = n * 10 + (*p++ - '0');
        if (n < 1 || n > 999) return arg_error(err, off, "prefix length out of range (max 999)%s", "");
        any = true;
    }
    if (!any) return arg_error(err, off, "malformed prefix=... directive%s", "");
    return true;
}

static bool option(FtsTable *f, const char *key, const char *val, uint32_t off, DbError *err) {
    if (ascii_casecmp_n(key, strlen(key), "tokenize", 8) == 0) {
        if (f->tok) return arg_error(err, off, "multiple tokenize=... directives%s", "");
        return set_tokenizer(f, val, off, err);
    }
    if (ascii_casecmp_n(key, strlen(key), "prefix", 6) == 0) return check_prefix(val, off, err);
    if (ascii_casecmp_n(key, strlen(key), "detail", 6) == 0) {
        if (ascii_casecmp_n(val, strlen(val), "full", 4) == 0) return true;
        return arg_error(err, off, "detail=%s is not supported (only detail=full)", val);
    }
    if (ascii_casecmp_n(key, strlen(key), "columnsize", 10) == 0) {
        if (strcmp(val, "0") == 0 || strcmp(val, "1") == 0) return true;
        return arg_error(err, off, "malformed columnsize=... directive: %s", val);
    }
    const bool content = ascii_casecmp_n(key, strlen(key), "content", 7) == 0;
    if (content || ascii_casecmp_n(key, strlen(key), "content_rowid", 13) == 0) {
        char **to = content ? &f->content : &f->content_rowid;
        if (*to) return arg_error(err, off, "multiple %s=... directives", key);
        *to = dupstr(val);
        return true;
    }
    if (ascii_casecmp_n(key, strlen(key), "contentless_delete", 18) == 0) {
        if (strcmp(val, "0") == 0 || strcmp(val, "1") == 0) return true;
        return arg_error(err, off, "malformed contentless_delete=... directive: %s", val);
    }
    return arg_error(err, off, "unrecognized option: \"%s\"", key);
}

typedef VEC(bool) BoolVec;

static bool one_arg(Table *t, FtsTable *f, BoolVec *unidx, bool loading, const char *arg, uint32_t off,
                    DbError *err) {
    const char *e = arg + strlen(arg);
    char *one, *two = NULL;
    const char *p = gobble_word(arg, e, &one);
    if (!p) return arg_error(err, off, "parse error in \"%s\"", arg);
    p = skip_space(p, e);
    bool ok = true;
    if (p < e && *p == '=') {
        p = gobble_word(p + 1, e, &two);
        if (!p || skip_space(p, e) != e) {
            ok = arg_error(err, off, "parse error in \"%s\"", arg);
        } else {
            ok = option(f, one, two, off, err);
        }
    } else {
        bool un = false;
        if (p < e) {
            p = gobble_word(p, e, &two);
            if (!p) {
                ok = arg_error(err, off, "parse error in \"%s\"", arg);
            } else if (ascii_casecmp_n(two, strlen(two), "unindexed", 9) != 0) {
                ok = arg_error(err, off, "unrecognized column option: %s", two);
            } else if (skip_space(p, e) != e) {
                ok = arg_error(err, off, "parse error in \"%s\"", arg);
            }
            un = true;
        }
        size_t n1 = strlen(one);
        if (ok && (ascii_casecmp_n(one, n1, "rank", 4) == 0 || ascii_casecmp_n(one, n1, "rowid", 5) == 0)) {
            ok = arg_error(err, off, "reserved fts5 column name: %s", one);
        }
        if (loading) {
            /* the columns came from the file: they must be these */
            size_t k = unidx->len;
            if (ok && ((int)k >= t->ncols || strcmp(t->cols[k].name, one) != 0)) {
                ok = arg_error(err, off, "fts5 column %s does not match the stored table", one);
            }
        } else if (ok && table_find_column(t, one) >= 0) {
            ok = arg_error(err, off, "duplicate fts5 column name: %s", one);
        } else if (ok) {
            table_add_column(t, one, "");
        }
        if (ok) vec_push(unidx, un);
    }
    free(one);
    free(two);
    return ok;
}

bool fts_table_create(Table *t, const CreateTable *c, bool loading, DbError *err) {
    if (ascii_casecmp_n(c->module, strlen(c->module), "fts5", 4) != 0) {
        db_error(err, "syntax_error", c->module_off, "no such module: %s", c->module);
        db_error_hint(err, "expected fts5, found '%s'", c->module);
        return false;
    }
    FtsTable *f = xcalloc(1, sizeof(FtsTable));
    BoolVec unidx = {0};
    bool ok = true;
    for (int i = 0; ok && i < c->nvargs; i++) ok = one_arg(t, f, &unidx, loading, c->vargs[i], c->varg_offs[i], err);
    if (ok && loading && (int)unidx.len != t->ncols) {
        db_error(err, "internal_error", c->name_off, "fts5 table %s does not match the stored table", c->name);
        ok = false;
    }
    if (ok && t->ncols == 0) {
        db_error(err, "syntax_error", c->name_off, "fts5 table %s needs at least one column", c->name);
        db_error_hint(err, "e.g. CREATE VIRTUAL TABLE %s USING fts5(body)", c->name);
        ok = false;
    }
    if (ok && !loading && f->content && ascii_casecmp_n(f->content, strlen(f->content), c->name, strlen(c->name)) == 0) {
        ok = arg_error(err, c->name_off, "content=%s is the fts5 table itself", f->content);
    }
    if (ok && !f->tok) ok = set_tokenizer(f, "", c->module_off, err);
    if (!ok) {
        vec_free(&unidx);
        fts_table_free(f);
        return false;
    }
    f->ncols = t->ncols;
    f->unindexed = xcalloc((size_t)f->ncols + 1, sizeof(bool));
    if (unidx.len) memcpy(f->unindexed, unidx.items, sizeof(bool) * unidx.len);
    vec_free(&unidx);
    f->sql = dupstr(c->vsql);
    f->name_len = c->vsql_name_len;
    t->fts = f;
    return true;
}

FtsTable *fts_table_clone(const FtsTable *f) {
    if (!f) return NULL;
    FtsTable *c = xcalloc(1, sizeof(FtsTable));
    c->sql = dupstr(f->sql);
    c->name_len = f->name_len;
    c->ncols = f->ncols;
    c->unindexed = xcalloc((size_t)f->ncols + 1, sizeof(bool));
    memcpy(c->unindexed, f->unindexed, sizeof(bool) * (size_t)f->ncols);
    c->content = f->content ? dupstr(f->content) : NULL;
    c->content_rowid = f->content_rowid ? dupstr(f->content_rowid) : NULL;
    c->tok_argc = f->tok_argc;
    c->tok_argv = xcalloc((size_t)f->tok_argc + 1, sizeof(char *));
    for (int i = 0; i < f->tok_argc; i++) c->tok_argv[i] = dupstr(f->tok_argv[i]);
    int unknown = 0;
    char msg[64];
    c->tok = fts_tokenizer_new((const char *const *)c->tok_argv, c->tok_argc, &unknown, msg, sizeof msg);
    if (f->rank) fts_table_rank(c, f->rank);
    return c;
}

/* bm25( [number [, number …]] ) */
bool fts_rank_weights(const char *text, int ncols, double *w) {
    const char *p = text + strspn(text, " \t\n");
    if (ascii_casecmp_n(p, 4, "bm25", 4) != 0) return false;
    p += 4 + strspn(p + 4, " \t\n");
    if (*p++ != '(') return false;
    for (int c = 0; c < ncols; c++) w[c] = 1.0;
    p += strspn(p, " \t\n");
    bool ok = *p == ')';
    for (int c = 0; !ok; c++) {
        const size_t n = strspn(p, "+-0123456789.eE");
        bool whole;
        const Value v = text_to_number(p, (uint32_t)n, &whole);
        if (!n || !whole) break;
        if (c < ncols) w[c] = v.type == VT_INT ? (double)v.u.i : v.u.r;
        p += n + strspn(p + n, " \t\n");
        ok = *p == ')';
        if (!ok && *p != ',') break;
        if (!ok) p += 1 + strspn(p + 1, " \t\n");
    }
    return ok && !p[1 + strspn(p + 1, " \t\n")];
}

bool fts_table_rank(FtsTable *f, const char *text) {
    double *w = xmalloc(sizeof *w * ((size_t)f->ncols + 1));
    const bool ok = fts_rank_weights(text, f->ncols, w);
    bool plain = true;
    for (int c = 0; c < f->ncols && ok; c++) plain &= w[c] == 1.0;
    if (ok) {
        char *kept = dupstr(text);
        free(f->rank);
        free(f->rank_w);
        f->rank = kept;
        f->rank_w = plain ? NULL : w;
    }
    if (!ok || plain) free(w);
    return ok;
}

#define SQL_PREFIX "CREATE VIRTUAL TABLE "

void fts_table_rename(FtsTable *f, const char *new_name) {
    StrBuf b;
    sb_init(&b);
    sb_puts(&b, SQL_PREFIX);
    sb_putc(&b, '"');
    for (const char *p = new_name; *p; p++) {
        if (*p == '"') sb_putc(&b, '"');
        sb_putc(&b, *p);
    }
    sb_putc(&b, '"');
    size_t name_len = b.len - strlen(SQL_PREFIX);
    sb_puts(&b, f->sql + strlen(SQL_PREFIX) + f->name_len);
    free(f->sql);
    f->sql = sb_take(&b);
    f->name_len = name_len;
}

bool fts_refuse(const Table *t, const char *what, uint32_t off, DbError *err) {
    db_error(err, "syntax_error", off, "virtual tables may not be %s", what);
    db_error_hint(err, "%s is an fts5 table; it can be queried, inserted into, updated, deleted from, "
                       "renamed and dropped (DROP TABLE %s, then CREATE VIRTUAL TABLE again)",
                  t->name, t->name);
    return false;
}

void fts_table_free(FtsTable *f) {
    if (!f) return;
    free(f->sql);
    free_words(f->tok_argv, f->tok_argc);
    if (f->tok) fts_tokenizer_free(f->tok);
    free(f->unindexed);
    free(f->content);
    free(f->content_rowid);
    free(f->rank);
    free(f->rank_w);
    free(f);
}
