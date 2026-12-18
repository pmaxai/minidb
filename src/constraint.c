/* Table constraints: DEFAULT values, NOT NULL, CHECK, PRIMARY KEY/UNIQUE
 * and the INTEGER PRIMARY KEY rowid alias. INSERT and UPDATE build all
 * new rows first and check them here before anything is stored, so a
 * failing statement changes nothing. */
#include "exec_int.h"
#include "parser.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* Stores the constraints of a CREATE TABLE in the new table t. */
bool table_set_constraints(Table *t, const CreateTable *c, DbError *err) {
    for (int i = 0; i < c->ncols; i++) {
        const ColumnDef *cd = &c->cols[i];
        t->cols[i].not_null = cd->not_null;
        if (cd->default_sql) t->cols[i].default_sql = xstrndup(cd->default_sql, strlen(cd->default_sql));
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
        TableKey key = {.cols = xmalloc(sizeof(int) * (size_t)kd->n), .n = kd->n, .primary = kd->primary};
        for (int j = 0; j < kd->n; j++) {
            key.cols[j] = table_find_column(t, kd->cols[j]);
            if (key.cols[j] < 0) {
                free(key.cols);
                return db_error(err, "no_such_column", kd->offs[j], "no such column: %s", kd->cols[j]);
            }
        }
        const char *ty = t->cols[key.cols[0]].decl_type;
        if (kd->primary && kd->n == 1 && ascii_casecmp_n(ty, strlen(ty), "INTEGER", 7) == 0) {
            t->ipk = key.cols[0]; /* rowid alias: unique through the rowid */
            free(key.cols);
            continue;
        }
        vec_push(&t->keys, key);
    }
    if (c->nchecks) {
        t->checks = xmalloc(sizeof(char *) * (size_t)c->nchecks);
        for (int i = 0; i < c->nchecks; i++) t->checks[i] = xstrndup(c->checks[i], strlen(c->checks[i]));
        t->nchecks = c->nchecks;
    }
    return true;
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
    eval_ctx_for(&cs->ctx, db, sl, err);
    return true;
}

bool cons_default(Cons *cs, int col, Value *out) {
    if (!cs->defaults[col]) {
        *out = (Value){0};
        return true;
    }
    return eval_expr(&cs->ctx, cs->defaults[col], out);
}

static bool keys_equal(const Value *a, const Value *b, const TableKey *k) {
    for (int j = 0; j < k->n; j++) {
        Value x = a[k->cols[j]], y = b[k->cols[j]];
        if (x.type == VT_NULL || y.type == VT_NULL) return false; /* NULLs are distinct */
        if (value_compare(x, y) != 0) return false;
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
static bool rowid_of(Cons *cs, Value *vals, int64_t *rowid, int64_t *next, bool assign,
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
            db_error(err, "datatype_mismatch", off, "datatype mismatch");
            db_error_hint(err, "column %s.%s is INTEGER PRIMARY KEY and needs an integer", t->name,
                          t->cols[t->ipk].name);
            return false;
        }
    } else if (!assign) {
        return true; /* UPDATE keeps the rowid */
    }
    if (*next == INT64_MAX) return db_error(err, "full", off, "database or disk is full: no free rowid");
    *rowid = ++*next;
    if (t->ipk >= 0) vals[t->ipk] = v_int(*rowid);
    return true;
}

static bool rowid_error(Cons *cs, const Value *vals, uint32_t off, DbError *err) {
    const Table *t = cs->t;
    if (t->ipk >= 0) {
        int col = t->ipk;
        TableKey rk = {.cols = &col, .n = 1, .primary = true};
        return key_error(cs, &rk, vals, off, err);
    }
    return db_error(err, "unique_violation", off, "UNIQUE constraint failed: %s.rowid", t->name);
}

/* Finds a row that new row i clashes with: a row that stays (*r) or an
 * earlier new row that is kept (*j); *key = the key (NULL = rowid).
 * check_rowid = false when its rowid is known to be unique. */
static bool find_clash(Cons *cs, Value **vals, const int64_t *rowids, size_t i, const bool *gone,
                       const bool *skip, bool check_rowid, long *r_out, long *j_out, const TableKey **key) {
    Table *t = cs->t;
    *r_out = *j_out = -1;
    *key = NULL;
    for (size_t r = 0; r < t->rows.len; r++) {
        if (gone && gone[r]) continue;
        const Row *row = t->rows.items[r];
        *r_out = (long)r;
        if (check_rowid && row->rowid == rowids[i]) return true;
        for (size_t k = 0; k < t->keys.len; k++) {
            *key = &t->keys.items[k];
            if (keys_equal(row->vals, vals[i], *key)) return true;
        }
    }
    *r_out = -1;
    for (size_t j = 0; j < i; j++) {
        if (skip && skip[j]) continue;
        *j_out = (long)j;
        *key = NULL;
        if (check_rowid && rowids[j] == rowids[i]) return true;
        for (size_t k = 0; k < t->keys.len; k++) {
            *key = &t->keys.items[k];
            if (keys_equal(vals[j], vals[i], *key)) return true;
        }
    }
    *j_out = -1;
    return false;
}

/* NOT NULL and CHECK for new row i. Returns 1 = ok, 0 = error, -1 = the
 * row is dropped (OR IGNORE). OR REPLACE puts the DEFAULT into a NULL. */
static int row_checks(Cons *cs, Value *vals, int64_t rowid, OnConflict oc, uint32_t off, DbError *err) {
    Table *t = cs->t;
    for (int c = 0; c < t->ncols; c++) {
        if (!t->cols[c].not_null || vals[c].type != VT_NULL) continue;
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
    for (int k = 0; k < t->nchecks; k++) {
        Value r;
        if (!eval_expr(&cs->ctx, cs->checks[k], &r)) return 0;
        if (value_truth(r) != 0) continue;
        if (oc == OC_IGNORE) return -1;
        db_error(err, "check_violation", off, "CHECK constraint failed: %s", t->checks[k]);
        db_error_hint(err, "table %s, constraint CHECK (%s)", t->name, t->checks[k]);
        return 0;
    }
    return 1;
}

bool cons_check(Cons *cs, Value **vals, int64_t *rowids, size_t n, bool *gone, bool *skip, OnConflict oc,
                bool assign, bool rowid_set, uint32_t off, DbError *err) {
    Table *t = cs->t;
    int64_t next = t->last_rowid; /* largest rowid in use so far */
    const size_t *src = cs->src_rows;
    for (size_t i = 0; i < n; i++) {
        int64_t max_before = next;
        if (src) {
            if (gone[src[i]]) { /* deleted by an earlier OR REPLACE */
                skip[i] = true;
                continue;
            }
            gone[src[i]] = true; /* its old version is being replaced */
        }
        if (assign || rowid_set) {
            if (!rowid_of(cs, vals[i], &rowids[i], &next, assign, off, err)) return false;
        }
        int ok = row_checks(cs, vals[i], rowids[i], oc, off, err);
        if (ok == 0) return false;
        if (ok < 0) {
            skip[i] = true;
            if (src) gone[src[i]] = false; /* the old row stays */
            next = max_before;
            continue;
        }
        /* a rowid above every rowid so far is unique without a scan */
        bool check_rowid = (assign || rowid_set) && rowids[i] <= max_before;
        if (!check_rowid && t->keys.len == 0) {
            cs->done_rows++;
            continue;
        }
        long r, j;
        const TableKey *key;
        while (find_clash(cs, vals, rowids, i, gone, skip, check_rowid, &r, &j, &key)) {
            if (oc == OC_IGNORE) {
                skip[i] = true;
                if (src) gone[src[i]] = false; /* the old row stays */
                next = max_before;
                break;
            }
            if (oc != OC_REPLACE) {
                return key ? key_error(cs, key, vals[i], off, err) : rowid_error(cs, vals[i], off, err);
            }
            if (r >= 0) gone[r] = true; /* REPLACE deletes the older row */
            else skip[j] = true;
        }
        if (!skip || !skip[i]) cs->done_rows++;
    }
    return true;
}
