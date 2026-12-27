#include "catrec.h"

#include "ast.h"
#include "error.h"
#include "fts.h"
#include "hashmap.h"
#include "labels.h"
#include "parser.h"

#include <string.h>

static void enc_keys(StrBuf *sb, const TableKey *k, size_t n) {
    enc_u32(sb, (uint32_t)n);
    for (size_t i = 0; i < n; i++) {
        enc_u32(sb, (uint32_t)k[i].n);
        for (int j = 0; j < k[i].n; j++) enc_u32(sb, (uint32_t)k[i].cols[j]);
        enc_u8(sb, (uint8_t)((k[i].colls != NULL) | (k[i].desc != NULL) << 1)); /* (bit 2 later: older records 0/1) */
        for (int j = 0; k[i].colls && j < k[i].n; j++) enc_u8(sb, (uint8_t)(k[i].colls[j] + 1));
        for (int j = 0; k[i].desc && j < k[i].n; j++) enc_u8(sb, k[i].desc[j]);
        enc_u8(sb, k[i].primary);
        enc_str(sb, k[i].name);
        enc_i64(sb, (int64_t)k[i].seq);
    }
}

static void enc_fkey(StrBuf *sb, const ForeignKey *f) {
    enc_u32(sb, (uint32_t)f->n);
    for (int k = 0; k < f->n; k++) enc_u32(sb, (uint32_t)f->cols[k]);
    enc_str(sb, f->parent);
    enc_u8(sb, (uint8_t)((f->to != NULL) | f->deferred << 1 | f->of_column << 2));
    for (int k = 0; f->to && k < f->n; k++) enc_str(sb, f->to[k]);
    enc_u8(sb, f->on_delete);
    enc_u8(sb, f->on_update);
}

/* The CREATE texts: the table's, then one per index of columns. */
/* An fts5 table's CREATE text, then the rank function if it has its own. */
enum { RANK_FOLLOWS = 1 };

static void enc_fts(StrBuf *sb, const FtsTable *f) {
    if (!f || !f->rank) {
        enc_str(sb, f ? f->sql : NULL);
        return;
    }
    StrBuf all;
    sb_init(&all);
    sb_puts(&all, f->sql);
    sb_putc(&all, RANK_FOLLOWS);
    sb_puts(&all, f->rank);
    enc_str(sb, sb_cstr(&all));
    sb_free(&all);
}

static bool has_texts(const Table *t) {
    bool any = t->sql;
    for (size_t i = 0; i < t->keys.len; i++) any |= t->keys.items[i].sql != NULL;
    for (size_t i = 0; i < t->indexes.len; i++) any |= t->indexes.items[i].sql != NULL;
    return any;
}

static void enc_texts(StrBuf *sb, const Table *t) {
    enc_str(sb, t->sql);
    for (size_t i = 0; i < t->keys.len; i++) enc_str(sb, t->keys.items[i].sql);
    for (size_t i = 0; i < t->indexes.len; i++) enc_str(sb, t->indexes.items[i].sql);
}

void catrec_enc_def(StrBuf *sb, const Table *t) {
    enc_str(sb, t->name);
    enc_i64(sb, (int64_t)t->seq);
    enc_u32(sb, (uint32_t)t->ncols);
    for (int i = 0; i < t->ncols; i++) {
        const Column *c = &t->cols[i];
        enc_str(sb, c->name);
        enc_str(sb, c->decl_type);
        enc_u8(sb, (uint8_t)(c->not_null | c->gen_stored << 1 | (c->fill != NULL) << 2)); /* (bits 2 and 4 later; 4: Column.fill at the end) */
        enc_u8(sb, (uint8_t)c->coll);
        enc_str(sb, c->default_sql);
        enc_str(sb, c->gen_sql);
        enc_str(sb, c->gen_model);
        enc_str(sb, c->gen_fp);
        if (c->fill) enc_value(sb, *c->fill);
    }
    enc_i64(sb, t->ipk);
    enc_keys(sb, t->keys.items, t->keys.len);
    enc_keys(sb, t->indexes.items, t->indexes.len);
    enc_u32(sb, (uint32_t)t->nchecks);
    for (int i = 0; i < t->nchecks; i++) enc_str(sb, t->checks[i].sql);
    enc_str(sb, t->view_sql);
    enc_fts(sb, t->fts);
    const bool texts = has_texts(t);
    bool places = false; /* (where the CHECKs were written) */
    for (int i = 0; i < t->nchecks; i++) places |= t->checks[i].col != CHECK_ANYWHERE;
    if (t->xindexes.len || t->strict || t->autoinc || t->conflicts || places || t->triggers.len || t->fkeys.len || t->norowid || texts) { /* (later additions: older records end before them) */
        enc_u32(sb, (uint32_t)t->xindexes.len);
        for (size_t i = 0; i < t->xindexes.len; i++) {
            const XIndex *x = &t->xindexes.items[i];
            enc_str(sb, x->name);
            enc_str(sb, x->sql);
            enc_u8(sb, (uint8_t)(x->unique | x->partial << 1));
            enc_i64(sb, (int64_t)x->seq);
        }
        /* table flags: 1 = STRICT, 2 = AUTOINCREMENT, 4 = the constraints'
         * ON CONFLICT actions follow (NOT NULL per column, the INTEGER
         * PRIMARY KEY, every key), 8 = after them, the column of each CHECK
         * (TableCheck.col + 2; since 2026-12-23), 16 = after them, the
         * triggers, 32 = after them, the foreign keys (both since 2026-12-24),
         * 64 = WITHOUT ROWID, 128 = at the end, its text and those of
         * its keys and indexes (Table.sql, TableKey.sql) */
        enc_u8(sb, (uint8_t)(t->strict | t->autoinc << 1 | t->conflicts << 2 | places << 3 | (t->triggers.len > 0) << 4 | (t->fkeys.len > 0) << 5 | t->norowid << 6 | texts << 7));
        for (int i = 0; t->conflicts && i < t->ncols; i++) enc_u8(sb, t->cols[i].nn_conflict);
        if (t->conflicts) enc_u8(sb, t->ipk_conflict);
        for (size_t i = 0; t->conflicts && i < t->keys.len; i++) enc_u8(sb, t->keys.items[i].conflict);
        for (int i = 0; places && i < t->nchecks; i++) enc_u32(sb, (uint32_t)(t->checks[i].col + 2));
        if (t->triggers.len) enc_u32(sb, (uint32_t)t->triggers.len);
        for (size_t i = 0; i < t->triggers.len; i++) {
            const Trigger *x = &t->triggers.items[i];
            enc_str(sb, x->name);
            enc_str(sb, x->sql);
            enc_u8(sb, (uint8_t)(x->event == ST_INSERT ? 0 : x->event == ST_UPDATE ? 1 : 2));
            enc_i64(sb, (int64_t)x->seq);
        }
        if (t->fkeys.len) enc_u32(sb, (uint32_t)t->fkeys.len);
        for (size_t i = 0; i < t->fkeys.len; i++) enc_fkey(sb, &t->fkeys.items[i]);
        if (texts) enc_texts(sb, t);
    }
}

uint64_t catrec_hash(const void *def, size_t n) { return hash_bytes(def, n) ^ ((uint64_t)n << 40); }

static char *dup_opt(const char *s) { return s ? xstrndup(s, strlen(s)) : NULL; }

static bool dec_keys(Dec *d, Arena *a, Table *t, bool plain) {
    uint32_t n = dec_u32(d);
    for (uint32_t i = 0; i < n && d->ok; i++) {
        uint32_t nc = dec_u32(d);
        if (!d->ok || nc == 0 || nc > (size_t)(d->end - d->p) / 4) return d->ok = false; /* (more than the table has: CREATE INDEX i ON t (a, a)) */
        TableKey k = {0};
        k.cols = xmalloc(sizeof(int) * (nc + 1));
        k.n = (int)nc;
        for (uint32_t j = 0; j < nc; j++) {
            uint32_t c = dec_u32(d);
            k.cols[j] = c < (uint32_t)t->ncols ? (int)c : 0;
            if (c >= (uint32_t)t->ncols) d->ok = false;
        }
        uint8_t has = dec_u8(d);
        if (has & 1) {
            k.colls = xmalloc(sizeof(int) * (nc + 1));
            for (uint32_t j = 0; j < nc; j++) {
                int v = (int)dec_u8(d) - 1;
                k.colls[j] = v <= COLL_RTRIM ? v : -1;
            }
        }
        if (has & 2) {
            k.desc = xmalloc(sizeof(bool) * (nc + 1));
            for (uint32_t j = 0; j < nc; j++) k.desc[j] = dec_u8(d) != 0;
        }
        k.primary = dec_u8(d) != 0;
        k.name = dup_opt(dec_str(d, a));
        k.seq = (uint64_t)dec_i64(d);
        catalog_seen_seq(k.seq);
        if (plain) vec_push(&t->indexes, k);
        else vec_push(&t->keys, k);
    }
    return d->ok;
}

static bool dec_columns(Dec *d, Arena *a, Table *t) {
    uint32_t ncols = dec_u32(d);
    for (uint32_t i = 0; i < ncols && d->ok; i++) {
        char *cname = dec_str(d, a), *type = dec_str(d, a);
        uint8_t nnb = dec_u8(d);
        bool nn = (nnb & 1) != 0;
        uint8_t coll = dec_u8(d);
        char *dflt = dec_str(d, a), *gen = dec_str(d, a), *gen_model = dec_str(d, a), *gen_fp = dec_str(d, a);
        if (!d->ok || !cname) return d->ok = false;
        table_add_column(t, cname, type ? type : "");
        Column *c = &t->cols[t->ncols - 1];
        c->not_null = nn;
        c->gen_stored = (nnb & 2) != 0;
        c->coll = coll <= COLL_RTRIM ? coll : COLL_BINARY;
        c->default_sql = dup_opt(dflt);
        c->gen_sql = dup_opt(gen);
        c->gen_model = dup_opt(gen_model);
        c->gen_fp = dup_opt(gen_fp);
        if (nnb & 4) c->fill = column_fill(dec_value(d, a));
    }
    return d->ok;
}

static bool dec_checks(Dec *d, Arena *a, Table *t) {
    uint32_t n = dec_u32(d);
    if (!d->ok || n > (uint32_t)(d->end - d->p)) return d->ok = false;
    if (n) t->checks = xmalloc(sizeof *t->checks * n);
    for (uint32_t i = 0; i < n; i++) {
        char *s = dec_str(d, a);
        t->checks[t->nchecks++] = (TableCheck){xstrndup(s ? s : "", s ? strlen(s) : 0), CHECK_ANYWHERE};
    }
    return d->ok;
}

/* The fts5 part of a table is made again from its CREATE text (and the rank
 * function behind it: enc_fts). */
static bool make_fts(Table *t, const char *kept, Arena *a) {
    DbError err = {0};
    const char *end = strchr(kept, RANK_FOLLOWS);
    const char *sql = end ? arena_strndup(a, kept, (size_t)(end - kept)) : kept;
    Stmt *st = parse_statement(a, sql, strlen(sql), &err);
    return st && st->kind == ST_CREATE_TABLE && st->create->module && fts_table_create(t, st->create, true, &err) &&
           (!end || fts_table_rank(t->fts, end + 1));
}

static void dec_triggers(Dec *d, Arena *a, Table *t) {
    const uint32_t n = dec_u32(d);
    if (!d->ok || n > (uint32_t)(d->end - d->p)) d->ok = false;
    for (uint32_t i = 0; i < n && d->ok; i++) {
        const char *name = dec_str(d, a), *sql = dec_str(d, a);
        const uint8_t ev = dec_u8(d);
        const uint64_t seq = (uint64_t)dec_i64(d);
        if (!d->ok || !name || !sql) {
            d->ok = false;
            break;
        }
        catalog_seen_seq(seq);
        vec_push(&t->triggers, ((Trigger){dup_opt(name), dup_opt(sql), NULL, ev == 0 ? ST_INSERT : ev == 1 ? ST_UPDATE : ST_DELETE, seq}));
    }
}

static char *dec_text(Dec *d, Arena *a) {
    const char *s = d->ok ? dec_str(d, a) : NULL;
    return s ? xstrndup(s, strlen(s)) : NULL;
}

static void dec_texts(Dec *d, Arena *a, Table *t) {
    t->sql = dec_text(d, a);
    for (size_t i = 0; i < t->keys.len; i++) t->keys.items[i].sql = dec_text(d, a);
    for (size_t i = 0; i < t->indexes.len; i++) t->indexes.items[i].sql = dec_text(d, a);
}

static void dec_fkeys(Dec *d, Arena *a, Table *t) {
    const uint32_t count = dec_u32(d);
    if (!d->ok || count > (uint32_t)(d->end - d->p)) d->ok = false;
    for (uint32_t i = 0; i < count && d->ok; i++) {
        const uint32_t n = dec_u32(d);
        if (!d->ok || !n || n > (uint32_t)(d->end - d->p)) {
            d->ok = false;
            break;
        }
        ForeignKey f = {.cols = xcalloc(n, sizeof *f.cols), .n = (int)n};
        for (uint32_t k = 0; k < n; k++) {
            const uint32_t c = dec_u32(d);
            if (c >= (uint32_t)t->ncols) d->ok = false;
            else f.cols[k] = (int)c;
        }
        const char *parent = dec_str(d, a);
        f.parent = xstrndup(parent ? parent : "", parent ? strlen(parent) : 0);
        const uint8_t bits = dec_u8(d);
        f.deferred = (bits & 2) != 0, f.of_column = (bits & 4) != 0;
        if (bits & 1) f.to = xcalloc(n, sizeof *f.to);
        for (uint32_t k = 0; f.to && k < n; k++) {
            const char *to = dec_str(d, a);
            f.to[k] = xstrndup(to ? to : "", to ? strlen(to) : 0);
        }
        f.on_delete = dec_u8(d), f.on_update = dec_u8(d);
        if (f.on_delete > FK_CASCADE || f.on_update > FK_CASCADE || !parent) d->ok = false;
        vec_push(&t->fkeys, f);
    }
}

static unsigned char dec_action(Dec *d) {
    uint8_t v = dec_u8(d);
    return v <= OC_ROLLBACK ? v : OC_NONE;
}

static void dec_conflicts(Dec *d, Table *t) {
    t->conflicts = true;
    for (int i = 0; i < t->ncols && d->ok; i++) t->cols[i].nn_conflict = dec_action(d);
    t->ipk_conflict = dec_action(d);
    for (size_t i = 0; i < t->keys.len && d->ok; i++) t->keys.items[i].conflict = dec_action(d);
}

Table *catrec_dec_def(Dec *d, Arena *a) {
    char *name = dec_str(d, a);
    if (!name) return NULL;
    Table *t = table_new(name);
    t->seq = (uint64_t)dec_i64(d);
    catalog_seen_seq(t->seq);
    bool ok = dec_columns(d, a, t);
    int64_t ipk = dec_i64(d);
    t->ipk = ipk >= 0 && ipk < t->ncols ? (int)ipk : -1;
    ok = ok && dec_keys(d, a, t, false) && dec_keys(d, a, t, true) && dec_checks(d, a, t);
    if (ok) {
        t->view_sql = dup_opt(dec_str(d, a));
        const char *fts = dec_str(d, a);
        ok = d->ok && (!fts || make_fts(t, fts, a));
    }
    if (ok && d->p < d->end) { /* indexes on expressions or with a WHERE */
        uint32_t n = dec_u32(d);
        if (!d->ok || n > (uint32_t)(d->end - d->p)) ok = d->ok = false;
        for (uint32_t i = 0; ok && i < n; i++) {
            const char *name = dec_str(d, a), *sql = dec_str(d, a);
            uint8_t flags = dec_u8(d);
            uint64_t seq = (uint64_t)dec_i64(d);
            if (!d->ok || !name || !sql) {
                ok = false;
                break;
            }
            XIndex x = {dup_opt(name), dup_opt(sql), (flags & 1) != 0, (flags & 2) != 0, seq};
            catalog_seen_seq(seq);
            vec_push(&t->xindexes, x);
        }
        uint8_t flags = ok && d->p < d->end ? dec_u8(d) : 0;
        if (flags & 1) table_set_strict(t, NULL);
        t->autoinc = (flags & 2) != 0;
        t->norowid = (flags & 64) != 0;
        if (t->norowid && !labels_key(t)) d->ok = false;
        if (flags & 4) dec_conflicts(d, t);
        for (int i = 0; (flags & 8) && i < t->nchecks && d->ok; i++) {
            const uint32_t at = dec_u32(d);
            t->checks[i].col = at < (uint32_t)t->ncols + 2 ? (int)at - 2 : CHECK_ANYWHERE;
        }
        if (flags & 16) dec_triggers(d, a, t);
        if (flags & 32) dec_fkeys(d, a, t);
        if (flags & 128) dec_texts(d, a, t);
        ok = ok && d->ok;
    }
    if (ok) return t;
    table_free(t);
    return NULL;
}

DirEntry *catrec_dec_dir(Dec *d, Arena *a, size_t *n, size_t *ni) {
    *n = *ni = 0;
    uint32_t format = dec_u32(d), k = dec_u32(d);
    if (!d->ok || (format != CATREC_FORMAT && format != 3 && format != CATREC_FORMAT_FILLS) || k > (size_t)(d->end - d->p) / 40) {
        d->ok = false;
        return NULL;
    }
    DirEntry *e = arena_alloc(a, sizeof(DirEntry) * ((size_t)k + 1));
    for (uint32_t i = 0; i < k; i++) {
        e[i].uid = (uint64_t)dec_i64(d);
        e[i].root = dec_u32(d);
        e[i].root_gen = (uint64_t)dec_i64(d);
        e[i].rows = (uint64_t)dec_i64(d);
        e[i].last_rowid = dec_i64(d);
        e[i].def_len = dec_u32(d);
    }
    uint32_t m = format == 3 ? 0 : dec_u32(d); /* (3: files made before indexes were stored) */
    if (!d->ok || m > (size_t)(d->end - d->p) / 68) {
        d->ok = false;
        return NULL;
    }
    e = arena_realloc(a, e, sizeof(DirEntry) * k, sizeof(DirEntry) * ((size_t)k + m + 1));
    for (uint32_t i = k; i < k + m; i++) {
        e[i] = (DirEntry){.uid = (uint64_t)dec_i64(d)};
        e[i].root = dec_u32(d);
        e[i].root_gen = (uint64_t)dec_i64(d);
        e[i].rows = (uint64_t)dec_i64(d);
        e[i].last_rowid = dec_i64(d);
        e[i].owner = (uint64_t)dec_i64(d);
        e[i].seq = (uint64_t)dec_i64(d);
        e[i].src_gen = (uint64_t)dec_i64(d);
        e[i].changed = (uint64_t)dec_i64(d);
        if (!e[i].owner) d->ok = false;
    }
    if (!d->ok) return NULL;
    *n = k;
    *ni = m;
    return e;
}

void catrec_enc_dir(StrBuf *sb, const DirEntry *e, size_t n, size_t ni, bool fills) {
    enc_u32(sb, fills ? CATREC_FORMAT_FILLS : CATREC_FORMAT);
    enc_u32(sb, (uint32_t)n);
    for (size_t i = 0; i < n; i++) {
        enc_i64(sb, (int64_t)e[i].uid);
        enc_u32(sb, e[i].root);
        enc_i64(sb, (int64_t)e[i].root_gen);
        enc_i64(sb, (int64_t)e[i].rows);
        enc_i64(sb, e[i].last_rowid);
        enc_u32(sb, e[i].def_len);
    }
    enc_u32(sb, (uint32_t)ni);
    for (size_t i = n; i < n + ni; i++) {
        enc_i64(sb, (int64_t)e[i].uid);
        enc_u32(sb, e[i].root);
        enc_i64(sb, (int64_t)e[i].root_gen);
        enc_i64(sb, (int64_t)e[i].rows);
        enc_i64(sb, e[i].last_rowid);
        enc_i64(sb, (int64_t)e[i].owner);
        enc_i64(sb, (int64_t)e[i].seq);
        enc_i64(sb, (int64_t)e[i].src_gen);
        enc_i64(sb, (int64_t)e[i].changed);
    }
}
