/* Table constraints: DEFAULT values, NOT NULL, CHECK, PRIMARY KEY/UNIQUE
 * and the INTEGER PRIMARY KEY rowid alias. INSERT and UPDATE build all
 * new rows first and check them here before anything is stored, so a
 * failing statement changes nothing. */
#include "xindex.h"
#include "colindex.h"
#include "embed.h"
#include "exec_int.h"
#include "parser.h"

#include <stdint.h>
#include <strings.h>
#include <stdlib.h>
#include <string.h>

/* Stores the constraints of a CREATE TABLE in the new table t. */
bool table_set_constraints(Table *t, const CreateTable *c, DbError *err) {
    for (int i = 0; i < c->ncols; i++) {
        const ColumnDef *cd = &c->cols[i];
        t->cols[i].not_null = cd->not_null;
        t->cols[i].nn_conflict = cd->nn_conflict;
        t->conflicts |= cd->nn_conflict != OC_NONE;
        if (cd->default_sql) t->cols[i].default_sql = xstrndup(cd->default_sql, strlen(cd->default_sql));
        if (cd->gen_sql) {
            if (cd->default_sql) {
                return db_error(err, "syntax_error", cd->gen_off, "generated column %s cannot have a default value",
                                cd->name);
            }
            t->cols[i].gen_sql = xstrndup(cd->gen_sql, strlen(cd->gen_sql));
            t->cols[i].gen_stored = cd->gen_stored;
            if (!column_track_model(&t->cols[i], cd->gen_off, err)) return false;
        }
    }
    for (int i = 0; i < c->ncols; i++) { /* AUTOINCREMENT: only on the INTEGER PRIMARY KEY (checked below) */
        t->autoinc = t->autoinc || c->cols[i].autoinc;
    }
    bool have_pk = false;
    for (int k = 0; k < c->nkeys; k++) {
        const KeyDef *kd = &c->keys[k];
        if (kd->primary) {
            if (have_pk) {
                return db_error(err, "syntax_error", kd->offs[0], "table %s has more than one primary key",
                                t->name);
            }
            have_pk = true;
        }
        TableKey key = {.cols = xmalloc(sizeof(int) * (size_t)kd->n), .colls = key_colls_dup(kd->colls, kd->n),
                        .n = kd->n, .primary = kd->primary, .conflict = kd->conflict, .seq = catalog_next_seq()};
        t->conflicts |= kd->conflict != OC_NONE;
        for (int j = 0; j < kd->n; j++) {
            key.cols[j] = table_find_column(t, kd->cols[j]);
            if (key.cols[j] < 0) {
                table_key_free(&key);
                return db_error(err, "no_such_column", kd->offs[j], "no such column: %s", kd->cols[j]);
            }
        }
        const char *ty = t->cols[key.cols[0]].decl_type;
        if (kd->primary && kd->n == 1 && !kd->desc && ascii_casecmp_n(ty, strlen(ty), "INTEGER", 7) == 0) {
            t->ipk = key.cols[0]; /* rowid alias: unique through the rowid */
            t->ipk_conflict = kd->conflict;
            table_key_free(&key);
            continue;
        }
        vec_push(&t->keys, key);
    }
    for (int i = 0; i < c->ncols; i++) {
        if (c->cols[i].autoinc && i != t->ipk) {
            return db_error(err, "syntax_error", c->cols[i].off, "AUTOINCREMENT is only allowed on an INTEGER PRIMARY KEY");
        }
    }
    if (c->nchecks) {
        t->checks = xmalloc(sizeof(char *) * (size_t)c->nchecks);
        for (int i = 0; i < c->nchecks; i++) t->checks[i] = xstrndup(c->checks[i], strlen(c->checks[i]));
        t->nchecks = c->nchecks;
    }
    return true;
}

static const Expr *find_embed(const Expr *e) {
    if (!e) return NULL;
    if (e->kind == EX_FUNC && ascii_casecmp_n(e->name, strlen(e->name), "embed", 5) == 0) return e;
    const Expr *r;
    if ((r = find_embed(e->a)) || (r = find_embed(e->b)) || (r = find_embed(e->c))) return r;
    for (int i = 0; i < e->nargs; i++) {
        if ((r = find_embed(e->args[i]))) return r;
    }
    return NULL;
}

bool column_track_model(Column *col, uint32_t off, DbError *err) {
    Arena a;
    arena_init(&a, 4096);
    const Expr *e = parse_expression(&a, col->gen_sql, strlen(col->gen_sql), err);
    const Expr *call = e ? find_embed(e) : NULL;
    bool ok = e != NULL;
    const char *name = NULL;
    bool known_model = call && call->nargs >= 1;
    if (known_model && call->nargs >= 2) {
        const Expr *m = call->args[1];
        known_model = m->kind == EX_LITERAL && m->lit.type == VT_TEXT;
        if (known_model) name = arena_strndup(&a, m->lit.u.s, m->lit.n);
    }
    const ModelInfo *info = known_model ? embed_model_info(name, err, off) : NULL;
    if (known_model && !info) ok = false;
    if (info) {
        const char *fp = embed_fingerprint(info);
        col->gen_model = xstrndup(info->name, strlen(info->name));
        col->gen_fp = xstrndup(fp, strlen(fp));
        if (call->nargs == 1) { /* embed(x) → embed(x, 'name') */
            StrBuf sb;
            sb_init(&sb);
            sb_append(&sb, col->gen_sql, call->end - 1);
            sb_puts(&sb, ", '");
            for (const char *c = info->name; *c; c++) {
                if (*c == '\'') sb_putc(&sb, '\''); /* quote doubled */
                sb_putc(&sb, *c);
            }
            sb_putc(&sb, '\'');
            sb_puts(&sb, col->gen_sql + call->end - 1);
            free(col->gen_sql);
            col->gen_sql = sb_take(&sb);
        }
    }
    arena_free(&a);
    return ok;
}

bool cons_model_ok(const Table *t, int col, uint32_t off, DbError *err) {
    const Column *c = &t->cols[col];
    if (!c->gen_model || embed_model_matches(c->gen_model, c->gen_fp)) return true;
    db_error(err, "model_changed", off, "model %s of generated column %s.%s is missing or its weights changed",
             c->gen_model, t->name, c->name);
    db_error_hint(err, "column %s.%s was made with model %s (fingerprint %s); rebuild the column (create it "
                  "again) to use the current models", t->name, c->name, c->gen_model, c->gen_fp);
    return false;
}

bool cons_prepare(Db *db, Table *t, const SourceList *sl, Cons *cs, DbError *err) {
    Arena *a = &db->stmt_arena;
    memset(cs, 0, sizeof *cs);
    cs->t = t;
    cs->defaults = arena_alloc(a, sizeof(Expr *) * (size_t)(t->ncols + 1));
    for (int i = 0; i < t->ncols; i++) {
        const char *d = t->cols[i].default_sql;
        if (!d) continue;
        cs->defaults[i] = parse_expression(a, d, strlen(d), err);
        if (!cs->defaults[i] || !bind_expr(cs->defaults[i], NULL, err)) return false;
    }
    cs->checks = arena_alloc(a, sizeof(Expr *) * (size_t)(t->nchecks + 1));
    for (int i = 0; i < t->nchecks; i++) {
        cs->checks[i] = parse_expression(a, t->checks[i], strlen(t->checks[i]), err);
        if (!cs->checks[i] || !bind_expr(cs->checks[i], sl, err)) return false;
    }
    cs->gens = arena_alloc(a, sizeof(Expr *) * (size_t)(t->ncols + 1));
    for (int i = 0; i < t->ncols; i++) {
        const char *g = t->cols[i].gen_sql;
        if (!g) continue;
        cs->gens[i] = parse_expression(a, g, strlen(g), err);
        if (!cs->gens[i] || !bind_expr(cs->gens[i], sl, err)) return false;
    }
    int loop;
    cs->gen_order = arena_alloc(a, sizeof(int) * (size_t)(t->ncols + 1));
    cs->ngens = gen_order(t, cs->gens, cs->gen_order, &loop, a);
    eval_ctx_for(&cs->ctx, db, sl, err);
    return xkeys_prepare(db, t, sl, &cs->xkeys, &cs->nxkeys, err);
}

bool cons_generated(Cons *cs, int col, const Value *vals, int64_t rowid, Value *out) {
    cs->ctx.row = vals;
    cs->ctx.rowid = rowid;
    bool ok = eval_expr(&cs->ctx, cs->gens[col], out);
    cs->ctx.row = NULL;
    return ok;
}

/* Finds up to max embed() calls with a constant (or no) model argument. */
static void find_embeds(const Expr *e, const Expr **found, int *nfound, int max) {
    if (!e || *nfound >= max || e->sub) return;
    if (e->kind == EX_FUNC && !e->agg && e->nargs >= 1 && strcasecmp(e->name, "embed") == 0 &&
        (e->nargs < 2 || e->args[1]->konst)) {
        /* a constant text is computed once per statement anyway */
        if (!e->args[0]->konst) found[(*nfound)++] = e;
        return; /* an embed() inside the text argument stays unbatched */
    }
    find_embeds(e->a, found, nfound, max);
    find_embeds(e->b, found, nfound, max);
    find_embeds(e->c, found, nfound, max);
    for (int i = 0; i < e->nargs; i++) find_embeds(e->args[i], found, nfound, max);
}

/* The slot of model m in b (added if there is room), or -1. */
static int batch_slot(EmbedBatch *b, LoadedModel *m) {
    for (int k = 0; k < b->n; k++) {
        if (b->m[k] == m) return k;
    }
    if (b->n == EMBED_BATCH_MODELS) return -1;
    b->m[b->n] = m;
    return b->n++;
}

void embed_batch_add(EmbedBatch *b, EvalCtx *ctx, const Expr *e) {
    const Expr *calls[4];
    int ncalls = 0;
    find_embeds(e, calls, &ncalls, 4);
    if (!ncalls) return;
    Arena *a = ctx->arena;
    DbError *keep = ctx->err, scratch = {0};
    ctx->err = &scratch; /* problems skip the text: embed() reports them */
    for (int k = 0; k < ncalls; k++) {
        const Expr *c = calls[k];
        const char *name = NULL;
        Value mv, purpose = v_null(), v;
        scratch = (DbError){0};
        if (c->nargs >= 2) {
            if (!eval_expr(ctx, c->args[1], &mv)) continue;
            if (mv.type != VT_NULL) {
                Value t = value_to_text(a, mv);
                name = arena_strndup(a, t.u.s, t.n);
            }
        }
        const ModelInfo *info = embed_model_info(name, &scratch, c->off);
        LoadedModel *m = info ? embed_load(info, &scratch, c->off) : NULL;
        int slot = m ? batch_slot(b, m) : -1;
        if (slot < 0) continue;
        if (c->nargs >= 3) {
            if (!eval_expr(ctx, c->args[2], &purpose)) continue;
            if (purpose.type != VT_NULL) purpose = value_to_text(a, purpose);
        }
        if (!eval_expr(ctx, c->args[0], &v) || v.type == VT_NULL) continue;
        Value t = value_to_text(a, v);
        size_t len;
        const char *text = embed_with_prompt(info, purpose.type == VT_NULL ? NULL : purpose.u.s,
                                             purpose.type == VT_NULL ? 0 : purpose.n, t.u.s, t.n, a, &len);
        vec_push(&b->texts[slot], text);
        vec_push(&b->lens[slot], len);
    }
    ctx->err = keep;
}

void embed_batch_run(EmbedBatch *b) {
    for (int k = 0; k < b->n; k++) {
        if (b->texts[k].len >= 2) embed_prefetch(b->m[k], b->texts[k].items, b->lens[k].items, b->texts[k].len);
    }
}

void embed_batch_free(EmbedBatch *b) {
    for (int k = 0; k < b->n; k++) {
        vec_free(&b->texts[k]);
        vec_free(&b->lens[k]);
    }
    b->n = 0;
}

void embed_batch_forget(EmbedBatch *b) {
    for (int k = 0; k < b->n; k++) embed_prefetch_forget(b->m[k], b->texts[k].items, b->lens[k].items, b->texts[k].len);
    embed_batch_free(b);
}

bool embed_calls_in(const Expr *e) {
    const Expr *calls[1];
    int n = 0;
    find_embeds(e, calls, &n, 1);
    return n > 0;
}

void cons_embed_prefetch(Cons *cs, int col, Value *const *rows, const int64_t *rowids, size_t n) {
    if (n < 2) return;
    EmbedBatch b = {0};
    for (size_t r = 0; r < n; r++) {
        const Value *row = rows[r];
        cs->ctx.row = row;
        cs->ctx.rowid = rowids ? rowids[r] : cs->t->ipk >= 0 && row[cs->t->ipk].type == VT_INT ? row[cs->t->ipk].u.i : 0;
        embed_batch_add(&b, &cs->ctx, cs->gens[col]);
    }
    cs->ctx.row = NULL;
    embed_batch_run(&b);
    embed_batch_free(&b);
}

static bool reads_changed(const Expr *e, const bool *changed) {
    if (!e) return false;
    if (e->kind == EX_COLUMN && e->depth == 0) return e->col < 0 || changed[e->col];
    if (e->kind == EX_SUBQUERY || e->kind == EX_EXISTS || e->sub) return true; /* be safe */
    if (reads_changed(e->a, changed) || reads_changed(e->b, changed) || reads_changed(e->c, changed)) return true;
    for (int i = 0; i < e->nargs; i++) {
        if (reads_changed(e->args[i], changed)) return true;
    }
    return false;
}

bool cons_gen_reads(const Cons *cs, int col, const bool *changed) {
    return reads_changed(cs->gens[col], changed);
}

bool generated_write_error(const Table *t, int col, uint32_t off, DbError *err) {
    db_error(err, "generated_column", off, "cannot write to generated column \"%s\"", t->cols[col].name);
    db_error_hint(err, "%s.%s is computed from (%s); write the columns it is computed from instead", t->name,
                  t->cols[col].name, t->cols[col].gen_sql);
    return false;
}

bool cons_default(Cons *cs, int col, Value *out) {
    if (!cs->defaults[col]) {
        *out = (Value){0};
        return true;
    }
    return eval_expr(&cs->ctx, cs->defaults[col], out);
}

/* Marks the table columns e reads (this row's, not subqueries'). */
static void mark_columns(const Expr *e, bool *used, int n) {
    if (!e) return;
    if (e->kind == EX_COLUMN && e->depth == 0 && e->col >= 0 && e->col < n) used[e->col] = true;
    mark_columns(e->a, used, n);
    mark_columns(e->b, used, n);
    mark_columns(e->c, used, n);
    for (int i = 0; i < e->nargs; i++) mark_columns(e->args[i], used, n);
}

static bool keys_equal(const Table *t, const Value *a, const Value *b, const TableKey *k) {
    for (int j = 0; j < k->n; j++) {
        Value x = a[k->cols[j]], y = b[k->cols[j]];
        if (x.type == VT_NULL || y.type == VT_NULL) return false; /* NULLs are distinct */
        if (value_compare_coll(x, y, key_coll(t, k, j)) != 0) return false; /* (NOCASE: 'A' = 'a') */
    }
    return true;
}

static bool key_error(Cons *cs, const TableKey *k, const Value *vals, uint32_t off, DbError *err) {
    const Table *t = cs->t;
    StrBuf cols = {0}, shown = {0};
    for (int j = 0; j < k->n; j++) {
        if (j) {
            sb_puts(&cols, ", ");
            sb_puts(&shown, ", ");
        }
        sb_printf(&cols, "%s.%s", t->name, t->cols[k->cols[j]].name);
        value_to_json(&shown, vals[k->cols[j]]);
    }
    db_error(err, k->primary ? "primary_key_violation" : "unique_violation", off,
             "UNIQUE constraint failed: %s", sb_cstr(&cols));
    db_error_hint(err, "table %s already has a row with %s = %s", t->name, sb_cstr(&cols), sb_cstr(&shown));
    sb_free(&cols);
    sb_free(&shown);
    return false;
}

/* Sets rowids[i] for INSERT (assign_rowids) or takes the rowid alias
 * column for UPDATE; returns false on a non-integer alias value. */
/* The rowid of a row being written: the INTEGER PRIMARY KEY or the given
 * rowid, else (assign) auto_id. *next: the largest rowid seen so far. */
static bool rowid_of(Cons *cs, Value *vals, int64_t *rowid, int64_t *next, bool assign, int64_t auto_id,
                     uint32_t off, DbError *err) {
    const Table *t = cs->t;
    if (t->ipk >= 0) {
        Value v = vals[t->ipk];
        if (v.type == VT_NULL && assign) {
            /* the next free number, below */
        } else if (v.type == VT_INT) {
            *rowid = v.u.i;
            if (*rowid > *next) *next = *rowid;
            return true;
        } else {
            db_error(err, "primary_key_violation", off, "datatype mismatch");
            StrBuf shown_sb;
            sb_init(&shown_sb);
            value_to_json(&shown_sb, v);
            char shown[64];
            snprintf(shown, sizeof shown, "%s", sb_cstr(&shown_sb));
            sb_free(&shown_sb);
            db_error_hint(err, "table %s, column %s (INTEGER PRIMARY KEY) takes integers only; value: %s", t->name,
                          t->cols[t->ipk].name, shown);
            return false;
        }
    } else if (!assign && !cs->rowid_given) {
        return true; /* UPDATE keeps the rowid */
    } else if (cs->rowid_given && (vals[t->ncols].type != VT_NULL || !assign)) {
        if (vals[t->ncols].type != VT_INT) {
            db_error(err, "primary_key_violation", off, "datatype mismatch");
            StrBuf shown_sb;
            sb_init(&shown_sb);
            value_to_json(&shown_sb, vals[t->ncols]);
            char shown[64];
            snprintf(shown, sizeof shown, "%s", sb_cstr(&shown_sb));
            sb_free(&shown_sb);
            db_error_hint(err, "table %s, the rowid takes integers only; value: %s", t->name, shown);
            return false;
        }
        *rowid = vals[t->ncols].u.i;
        if (*rowid > *next) *next = *rowid;
        return true;
    }
    if (auto_id == INT64_MIN) return db_error(err, "internal_error", off, "database or disk is full: no free rowid");
    *rowid = auto_id;
    if (*rowid > *next) *next = *rowid;
    if (t->ipk >= 0) vals[t->ipk] = v_int(*rowid);
    return true;
}

/* SQLite, when the largest rowid is already INT64_MAX: random positive
 * rowids until one is free (100 tries; INT64_MIN = none found, "database
 * or disk is full"). Free: no row that stays and no earlier new row has
 * it. Rare, so plain scans. */
static int64_t random_free_rowid(const Table *t, const bool *gone, const int64_t *rowids, const bool *skip,
                                 size_t i) {
    static _Thread_local uint64_t state = 0x9E3779B97F4A7C15u;
    for (int tries = 0; tries < 100; tries++) {
        state ^= state << 13;
        state ^= state >> 7;
        state ^= state << 17;
        int64_t cand = (int64_t)(state >> 1);
        if (cand == 0) continue;
        bool used = false;
        for (size_t r = 0; r < t->rows.len && !used; r++)
            used = !(gone && gone[r]) && t->rows.items[r]->rowid == cand;
        for (size_t k = 0; k < i && !used; k++) used = !(skip && skip[k]) && rowids[k] == cand;
        if (!used) return cand;
    }
    return INT64_MIN;
}

/* The largest rowid among the table's rows an earlier row's REPLACE did
 * not delete (gone; NULL = none was); false if there is none. */
static bool live_max(Table *t, const bool *gone, int64_t *max) {
    if (!gone) { /* nothing deleted: the table's own (an order check or a scan per statement cost O(rows)) */
        if (!t->rows.len) return false;
        *max = t->last_rowid;
        return true;
    }
    if (colidx_rowid_ordered(t)) {
        for (size_t r = t->rows.len; r-- > 0;) {
            if (!gone || !gone[r]) {
                *max = t->rows.items[r]->rowid;
                return true;
            }
        }
        return false;
    }
    bool any = false;
    for (size_t r = 0; r < t->rows.len; r++) {
        if (gone && gone[r]) continue;
        if (!any || t->rows.items[r]->rowid > *max) *max = t->rows.items[r]->rowid;
        any = true;
    }
    return any;
}

static bool rowid_error(Cons *cs, const Value *vals, uint32_t off, DbError *err) {
    const Table *t = cs->t;
    if (t->ipk >= 0) {
        int col = t->ipk;
        TableKey rk = {.cols = &col, .n = 1, .primary = true};
        return key_error(cs, &rk, vals, off, err);
    }
    db_error(err, "unique_violation", off, "UNIQUE constraint failed: %s.rowid", t->name);
    if (cs->rowid_given && vals[t->ncols].type == VT_INT && cs->src_rows) { /* UPDATE … SET rowid */
        db_error_hint(err, "table %s already has a row with rowid %lld; use another rowid, or UPDATE OR REPLACE",
                      t->name, (long long)vals[t->ncols].u.i);
    } else if (cs->rowid_given && vals[t->ncols].type == VT_INT) {
        db_error_hint(err, "table %s already has a row with rowid %lld; use another rowid, NULL for the "
                           "next free one, or INSERT OR REPLACE",
                      t->name, (long long)vals[t->ncols].u.i);
    }
    return false;
}

/* Does a row with values v and rowid rid clash with new row i on key k
 * (k < 0: the rowid)? */
static bool key_match(const Table *t, int k, const Value *v, int64_t rid, const Value *vi, int64_t ridi) {
    if (k < 0) return rid == ridi;
    return keys_equal(t, v, vi, &t->keys.items[k]);
}

/* Big statements (many new rows) find clashes through a hash of every
 * key value (and rowid) instead of a scan of all rows per new row.
 * Entries: positions 0..nrows-1 = table rows, nrows + j = new row j
 * (added once checked). Chains are filtered by gone/skip when read. */
typedef struct KeyHash {
    HashMap map;  /* probe bytes -> 1 + index of the chain's first entry */
    VEC(size_t) pos;
    VEC(size_t) next; /* 1 + index of the next entry, 0 = end */
    size_t nrows;
    StrBuf sb;
} KeyHash;

enum { KEYHASH_MIN_ROWS = 16 };

/* The bytes of key's value in vals, in the key's collations (equal keys,
 * equal bytes), appended to out; false if a key part is NULL. */
static bool key_bytes(StrBuf *out, const Table *t, const TableKey *key, const Value *vals) {
    Value parts[key->n > 0 ? key->n : 1];
    char *folded[key->n > 0 ? key->n : 1];
    for (int j = 0; j < key->n; j++) {
        parts[j] = vals[key->cols[j]];
        folded[j] = NULL;
        if (parts[j].type == VT_NULL) {
            for (int x = 0; x < j; x++) free(folded[x]);
            return false; /* NULLs never clash */
        }
        int coll = key_coll(t, key, j);
        if (coll && parts[j].type == VT_TEXT) { /* the collation's form: equal keys hash alike */
            Value p = parts[j];
            uint32_t n = p.n;
            if (coll == COLL_RTRIM) {
                while (n && p.u.s[n - 1] == ' ') n--;
                parts[j] = v_text(p.u.s, n);
            } else {
                folded[j] = xmalloc((size_t)n + 1);
                for (uint32_t i = 0; i < n; i++) {
                    char c = p.u.s[i];
                    folded[j][i] = c >= 'A' && c <= 'Z' ? (char)(c + 32) : c;
                }
                parts[j] = v_text(folded[j], n);
            }
        }
    }
    distinct_key(out, parts, key->n);
    for (int j = 0; j < key->n; j++) free(folded[j]);
    return true;
}

/* Probe bytes for key k (k < 0: the rowid); false if a key part is NULL. */
static bool kh_probe(KeyHash *h, const Table *t, int k, const Value *vals, int64_t rowid) {
    sb_clear(&h->sb);
    sb_append(&h->sb, (const char *)&k, sizeof k);
    if (k < 0) {
        sb_append(&h->sb, (const char *)&rowid, sizeof rowid);
        return true;
    }
    return key_bytes(&h->sb, t, &t->keys.items[k], vals);
}

/* ---- persistent key lookups (Table.keyidx) ---- */

enum { KEYIDX_MIN_ROWS = 64 }; /* (smaller tables: a scan is as fast) */

/* Key k's lookup, caught up with the table (rebuilt if stale); NULL for
 * small tables. */
static KeyIdx *key_index(Table *t, const TableKey *key) {
    if (t->rows.len < KEYIDX_MIN_ROWS) return NULL;
    KeyIdx *ki = NULL;
    for (int i = 0; i < t->nkeyidx && !ki; i++) {
        if (t->keyidx[i].seq == key->seq) ki = &t->keyidx[i];
    }
    if (!ki) {
        t->keyidx = xrealloc(t->keyidx, sizeof(KeyIdx) * (size_t)(t->nkeyidx + 1));
        ki = &t->keyidx[t->nkeyidx++];
        memset(ki, 0, sizeof *ki);
        hm_init(&ki->map, false);
        ki->seq = key->seq;
        ki->version = UINT64_MAX; /* (not valid yet: no table reaches this version) */
    }
    if (ki->version != t->version || ki->nrows > t->rows.len) {
        /* stale: rebuild only if the last build paid off (8+ lookups), or
         * after 256 scans instead (UPDATE-heavy work stales it per statement) */
        if (t->ki_built && t->ki_hits < 8 && t->ki_declined < 256) {
            t->ki_declined++;
            return NULL;
        }
        t->ki_built = true;
        t->ki_hits = 0;
        t->ki_declined = 0;
        hm_free(&ki->map);
        hm_init(&ki->map, false);
        ki->nrows = 0;
        ki->version = t->version;
    }
    StrBuf sb;
    sb_init(&sb);
    for (size_t r = ki->nrows; r < t->rows.len; r++) {
        Row *row = t->rows.items[r];
        sb_clear(&sb);
        if (key_bytes(&sb, t, key, row->vals)) hm_put(&ki->map, sb.buf, sb.len, row);
    }
    sb_free(&sb);
    ki->nrows = t->rows.len;
    t->ki_hits++;
    return ki;
}

/* The table row holding vals' key (NULL: none, or vals has a NULL in it);
 * *used = whether the lookup answered (false: the caller scans). */
static Row *key_lookup(Table *t, const TableKey *key, const Value *vals, bool *used) {
    KeyIdx *ki = key_index(t, key);
    *used = ki != NULL;
    if (!ki) return NULL;
    StrBuf sb;
    sb_init(&sb);
    void *hit = NULL;
    if (key_bytes(&sb, t, key, vals)) hm_get(&ki->map, sb.buf, sb.len, &hit);
    sb_free(&sb);
    return hit && keys_equal(t, ((Row *)hit)->vals, vals, key) ? hit : NULL;
}

Row *cons_key_find(Table *t, const TableKey *key, const Value *vals, bool *used) {
    return key_lookup(t, key, vals, used);
}

/* The position of row in t (rows in rowid order: a binary search). */
static long row_position(const Table *t, const Row *row) {
    if (!t->unsorted) {
        size_t lo = 0, hi = t->rows.len;
        while (lo < hi) {
            size_t mid = lo + (hi - lo) / 2;
            if (t->rows.items[mid]->rowid < row->rowid) lo = mid + 1;
            else hi = mid;
        }
        if (lo < t->rows.len && t->rows.items[lo] == row) return (long)lo;
    }
    for (size_t r = 0; r < t->rows.len; r++) {
        if (t->rows.items[r] == row) return (long)r;
    }
    return -1;
}

static void kh_add(KeyHash *h, const Table *t, const Value *vals, int64_t rowid, size_t pos) {
    for (int k = -1; k < (int)t->keys.len; k++) {
        if (!kh_probe(h, t, k, vals, rowid)) continue;
        void *head = NULL;
        hm_get(&h->map, h->sb.buf, h->sb.len, &head);
        vec_push(&h->pos, pos);
        vec_push(&h->next, (size_t)(uintptr_t)head);
        hm_put(&h->map, h->sb.buf, h->sb.len, (void *)(uintptr_t)h->pos.len);
    }
}

static KeyHash *kh_build(const Table *t) {
    KeyHash *h = xmalloc(sizeof *h);
    memset(h, 0, sizeof *h);
    hm_init(&h->map, false);
    sb_init(&h->sb);
    h->nrows = t->rows.len;
    for (size_t r = 0; r < t->rows.len; r++) {
        const Row *row = t->rows.items[r];
        kh_add(h, t, row->vals, row->rowid, r);
    }
    return h;
}

static void kh_free(KeyHash *h) {
    if (!h) return;
    hm_free(&h->map);
    vec_free(&h->pos);
    vec_free(&h->next);
    sb_free(&h->sb);
    free(h);
}

/* The constraints find_among looks at: all, or those (not) written ON
 * CONFLICT REPLACE. */
typedef enum { KEYS_ALL, KEYS_STRICT, KEYS_REPLACE } Among;

/* Finds a row that new row i clashes with: a row that stays (*r) or an
 * earlier new row that is kept (*j); *key = the key (NULL = rowid).
 * check_rowid = false when its rowid is known to be unique. Keys are
 * tried in SQLite's order (the rowid, then the newest key first; among
 * the REPLACE ones the rowid last), so the error names the same
 * constraint; per key, table rows come first. */
static bool find_among(Cons *cs, Value **vals, const int64_t *rowids, size_t i, const bool *gone, const bool *skip,
                       bool check_rowid, Among which, long *r_out, long *j_out, const TableKey **key, int *xk,
                       DbError *err) {
    Table *t = cs->t;
    KeyHash *h = cs->kh;
    int nkeys = (int)t->keys.len;
    *r_out = *j_out = -1;
    *key = NULL;
    *xk = -1;
    /* the next unique XIndex to try (newest first, as SQLite's index list) */
    int xi = which == KEYS_REPLACE ? -1 : cs->nxkeys - 1;
    const int first = check_rowid && which != KEYS_REPLACE ? -1 : 0;
    const int end = check_rowid && which == KEYS_REPLACE ? nkeys + 1 : nkeys;
    for (int ki = first; ki < end; ki++) {
        int k = ki < 0 || ki == nkeys ? -1 : nkeys - 1 - ki;
        for (; k >= 0 && xi >= 0 && cs->xkeys[xi].x->seq > t->keys.items[k].seq; xi--) {
            bool found;
            if (!xkey_clash(&cs->ctx, &cs->xkeys[xi], t, vals[i], rowids[i], gone, skip, r_out, j_out, &found, err)) {
                *xk = -2; /* (an error evaluating it) */
                return true;
            }
            if (found) {
                *key = NULL;
                *xk = xi;
                return true;
            }
        }
        *key = k < 0 ? NULL : &t->keys.items[k];
        if (which != KEYS_ALL && ((k < 0 ? t->ipk_conflict : (*key)->conflict) == OC_REPLACE) != (which == KEYS_REPLACE)) continue;
        if (h) {
            if (!kh_probe(h, t, k, vals[i], rowids[i])) continue;
            void *head = NULL;
            if (!hm_get(&h->map, h->sb.buf, h->sb.len, &head)) continue;
            size_t best_r = SIZE_MAX, best_j = SIZE_MAX;
            for (size_t e = (size_t)(uintptr_t)head; e; e = h->next.items[e - 1]) {
                size_t p = h->pos.items[e - 1];
                if (p < h->nrows) {
                    const Row *row = t->rows.items[p];
                    if (p < best_r && !(gone && gone[p]) && key_match(t, k, row->vals, row->rowid, vals[i], rowids[i]))
                        best_r = p;
                } else {
                    size_t j = p - h->nrows;
                    if (j < best_j && !(skip && skip[j]) && key_match(t, k, vals[j], rowids[j], vals[i], rowids[i]))
                        best_j = j;
                }
            }
            if (best_r != SIZE_MAX) *r_out = (long)best_r;
            else if (best_j != SIZE_MAX) *j_out = (long)best_j;
            else continue;
            return true;
        }
        bool used = false;
        if (k < 0 && !t->unsorted) { /* the rowid: rows are in rowid order */
            size_t lo = 0, hi = t->rows.len;
            while (lo < hi) {
                size_t mid = lo + (hi - lo) / 2;
                if (t->rows.items[mid]->rowid < rowids[i]) lo = mid + 1;
                else hi = mid;
            }
            used = true;
            if (lo < t->rows.len && t->rows.items[lo]->rowid == rowids[i] && !(gone && gone[lo])) {
                *r_out = (long)lo;
                return true;
            }
        } else if (k >= 0) { /* a unique key: the table's lookup for it */
            Row *hit = key_lookup(t, *key, vals[i], &used);
            long r = hit ? row_position(t, hit) : -1;
            if (r >= 0 && !(gone && gone[r])) {
                *r_out = r;
                return true;
            }
        }
        for (size_t r = 0; r < t->rows.len && !used; r++) {
            const Row *row = t->rows.items[r];
            if (!(gone && gone[r]) && key_match(t, k, row->vals, row->rowid, vals[i], rowids[i])) {
                *r_out = (long)r;
                return true;
            }
        }
        for (size_t j = 0; j < i; j++) {
            if (!(skip && skip[j]) && key_match(t, k, vals[j], rowids[j], vals[i], rowids[i])) {
                *j_out = (long)j;
                return true;
            }
        }
    }
    *key = NULL;
    for (; xi >= 0; xi--) { /* unique indexes on expressions / partial ones older than every key */
        bool found;
        if (!xkey_clash(&cs->ctx, &cs->xkeys[xi], t, vals[i], rowids[i], gone, skip, r_out, j_out, &found, err)) {
            *xk = -2; /* (an error evaluating it) */
            return true;
        }
        if (found) {
            *xk = xi;
            return true;
        }
    }
    return false;
}

/* With the constraints' own actions (stmt = OC_NONE), REPLACE comes last:
 * a row that breaks another constraint deletes nothing. */
static bool find_clash(Cons *cs, Value **vals, const int64_t *rowids, size_t i, const bool *gone, const bool *skip,
                       bool check_rowid, OnConflict stmt, long *r, long *j, const TableKey **key, int *xk, DbError *err) {
    if (stmt != OC_NONE || !cs->t->conflicts) {
        return find_among(cs, vals, rowids, i, gone, skip, check_rowid, KEYS_ALL, r, j, key, xk, err);
    }
    return find_among(cs, vals, rowids, i, gone, skip, check_rowid, KEYS_STRICT, r, j, key, xk, err) ||
           find_among(cs, vals, rowids, i, gone, skip, check_rowid, KEYS_REPLACE, r, j, key, xk, err);
}

/* What a violated constraint does: OR … of the statement, else its own. */
static OnConflict action_of(OnConflict stmt, int own) {
    return stmt != OC_NONE ? stmt : own != OC_NONE ? (OnConflict)own : OC_ABORT;
}

int cons_row_checks(Cons *cs, Value *vals, int64_t rowid, OnConflict stmt, uint32_t off, DbError *err) {
    Table *t = cs->t;
    for (int c = 0; c < t->ncols; c++) {
        if (!t->cols[c].not_null || vals[c].type != VT_NULL) continue;
        const OnConflict oc = cs->failed = action_of(stmt, t->cols[c].nn_conflict);
        if (oc == OC_IGNORE) return -1;
        if (oc == OC_REPLACE && cs->defaults[c]) {
            Value d;
            if (!cons_default(cs, c, &d)) return 0;
            vals[c] = apply_affinity(cs->ctx.arena, d, t->cols[c].aff);
            if (vals[c].type != VT_NULL) continue;
        }
        db_error(err, "not_null_violation", off, "NOT NULL constraint failed: %s.%s", t->name,
                 t->cols[c].name);
        db_error_hint(err, "column %s.%s of table %s cannot be NULL (value: null)", t->name,
                      t->cols[c].name, t->name);
        return 0;
    }
    cs->ctx.row = vals;
    cs->ctx.rowid = rowid;
    const OnConflict oc = cs->failed = action_of(stmt, OC_NONE);
    for (int k = 0; k < t->nchecks; k++) {
        Value r;
        if (!eval_expr(&cs->ctx, cs->checks[k], &r)) return 0;
        if (value_truth(r) != 0) continue;
        if (oc == OC_IGNORE) return -1;
        db_error(err, "check_violation", off, "CHECK constraint failed: %s", t->checks[k]);
        /* the values of the columns the constraint reads */
        bool used[256] = {false};
        StrBuf shown = {0};
        mark_columns(cs->checks[k], used, t->ncols < 256 ? t->ncols : 256);
        for (int c = 0; c < t->ncols && c < 256; c++) {
            if (!used[c]) continue;
            sb_printf(&shown, "%s%s = ", shown.len ? ", " : "", t->cols[c].name);
            value_to_json(&shown, vals[c]);
        }
        db_error_hint(err, "table %s, constraint CHECK (%s)%s%s", t->name, t->checks[k], shown.len ? "; values: " : "",
                      sb_cstr(&shown));
        sb_free(&shown);
        return 0;
    }
    return 1;
}

static bool check_rows(Cons *cs, Value **vals, int64_t *rowids, size_t n, bool *gone, bool *skip, OnConflict stmt,
                       bool assign, bool rowid_set, uint32_t off, DbError *err) {
    Table *t = cs->t;
    int64_t next = t->last_rowid; /* largest rowid in use so far (for the no-scan shortcut) */
    const size_t *src = cs->src_rows;
    /* SQLite's next rowid: the largest of the rows in the table at that
     * moment, + 1 (1 if there are none): the old rows an earlier row's
     * REPLACE deleted no longer count, the rows taken so far do */
    int64_t emax = 0, nmax = 0;
    bool eany = false, nany = false, edirty = true, ndirty = false, any_gone = false;
    for (size_t i = 0; i < n; i++) {
        int64_t max_before = next;
        cs->at = i;
        if (src) {
            if (gone[src[i]]) { /* deleted by an earlier OR REPLACE */
                skip[i] = cs->taken = true;
                continue;
            }
            gone[src[i]] = true; /* its old version is being replaced */
            any_gone = true;
        }
        if (assign || rowid_set) {
            int64_t auto_id = 0;
            if (assign) {
                if (edirty) eany = live_max(t, any_gone ? gone : NULL, &emax), edirty = false;
                if (ndirty) { /* a taken row was replaced by a later one */
                    nany = false;
                    for (size_t k = 0; k < i; k++) {
                        if (skip && skip[k]) continue;
                        if (!nany || rowids[k] > nmax) nmax = rowids[k];
                        nany = true;
                    }
                    ndirty = false;
                }
                int64_t m = eany && nany ? (emax > nmax ? emax : nmax) : eany ? emax : nany ? nmax : 0;
                if (t->autoinc && t->last_rowid > m) m = t->last_rowid; /* (AUTOINCREMENT: past every rowid ever) */
                auto_id = m == INT64_MAX ? random_free_rowid(t, gone, rowids, skip, i) : m + 1;
            }
            if (!rowid_of(cs, vals[i], &rowids[i], &next, assign, auto_id, off, err)) return false;
        }
        int ok = cons_row_checks(cs, vals[i], rowids[i], stmt, off, err);
        if (ok == 0) return false;
        if (ok < 0) {
            skip[i] = true;
            if (src) gone[src[i]] = false; /* the old row stays */
            next = max_before;
            continue;
        }
        /* a rowid above every rowid so far is unique without a scan */
        bool check_rowid = (assign || rowid_set) && rowids[i] <= max_before;
        if (!check_rowid && t->keys.len == 0 && cs->nxkeys == 0) {
            if (!nany || rowids[i] > nmax) nmax = rowids[i];
            nany = true;
            cs->done_rows++;
            continue;
        }
        long r, j;
        const TableKey *key;
        int xk;
        while (find_clash(cs, vals, rowids, i, gone, skip, check_rowid, stmt, &r, &j, &key, &xk, err)) {
            if (xk == -2) return false;
            const OnConflict oc = cs->failed = action_of(stmt, xk >= 0 ? OC_NONE : key ? key->conflict : t->ipk_conflict);
            if (oc == OC_IGNORE) {
                skip[i] = true;
                if (src) gone[src[i]] = false; /* the old row stays */
                next = max_before;
                break;
            }
            if (oc != OC_REPLACE) {
                if (xk >= 0) return xkey_error(t, &cs->xkeys[xk], vals[i], off, err);
                return key ? key_error(cs, key, vals[i], off, err) : rowid_error(cs, vals[i], off, err);
            }
            if (r >= 0) gone[r] = true, edirty = true, any_gone = true; /* REPLACE deletes the older row */
            else skip[j] = true, ndirty = true;
        }
        if (!skip || !skip[i]) {
            if (!nany || rowids[i] > nmax) nmax = rowids[i];
            nany = true;
            cs->done_rows++;
            if (cs->kh) kh_add(cs->kh, t, vals[i], rowids[i], cs->kh->nrows + i);
            for (int x = 0; x < cs->nxkeys; x++) xkey_add(&cs->ctx, &cs->xkeys[x], vals[i], rowids[i], i);
        }
    }
    return true;
}

bool cons_check(Cons *cs, Value **vals, int64_t *rowids, size_t n, bool *gone, bool *skip, OnConflict oc,
                bool assign, bool rowid_set, uint32_t off, DbError *err) {
    cs->kh = n >= KEYHASH_MIN_ROWS && cs->t->keys.len > 0 ? kh_build(cs->t) : NULL;
    xkeys_free(cs->xkeys, cs->nxkeys); /* (each call starts from the table's rows) */
    bool ok = check_rows(cs, vals, rowids, n, gone, skip, oc, assign, rowid_set, off, err);
    kh_free(cs->kh);
    cs->kh = NULL;
    xkeys_free(cs->xkeys, cs->nxkeys);
    return ok;
}
