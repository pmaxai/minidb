/* Compound SELECTs: UNION [ALL], INTERSECT, EXCEPT (left-associative),
 * with ORDER BY / LIMIT on the combined rows. See exec_int.h. */
#include "exec_int.h"
#include "setops.h"

#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* Result rows of one core, copied into the statement arena. */
typedef struct RowBuf {
    Arena *a;
    int ncols;                /* -1 until the first core starts */
    const char *const *names; /* from the first core */
    const char *op;           /* for the column count error */
    uint32_t off;
    VEC(Value *) rows;
    int *aff;                 /* the compound's column affinities so far (-1 none) */
    const char **decl0;       /* the first core's declared types (NULL: unknown) */
    size_t enough;            /* so many rows are (0: all are wanted) */
} RowBuf;

static bool num_aff(int a) { return a == AFF_NUMERIC || a == AFF_INTEGER || a == AFF_REAL; }

static bool buf_begin(RowSink *k, int ncols, const char *const *names) {
    RowBuf *b = k->ud;
    if (b->ncols >= 0 && ncols != b->ncols) {
        return db_error(k->err, "syntax_error", b->off,
                        "SELECTs to the left and right of %s do not have the same number of result columns",
                        b->op);
    }
    b->ncols = ncols;
    if (!b->names) b->names = names;
    if (!b->decl0 && k->decl) {
        b->decl0 = arena_alloc(b->a, sizeof(char *) * (size_t)(ncols + 1));
        for (int i = 0; i < ncols; i++) b->decl0[i] = k->decl[i];
    }
    if (!b->aff) { /* (the compound's are known when all cores ran: compound_types) */
        b->aff = arena_alloc(b->a, sizeof(int) * (size_t)(ncols + 1));
        for (int i = 0; i < ncols; i++) b->aff[i] = k->aff ? k->aff[i] : -1;
    }
    return true;
}

static bool buf_row(RowSink *k, const Value *vals) {
    RowBuf *b = k->ud;
    Value *copy = arena_alloc_raw(b->a, sizeof(Value) * (size_t)(b->ncols + 1));
    memcpy(copy, vals, sizeof(Value) * (size_t)b->ncols);
    vec_push(&b->rows, copy);
    return b->rows.len != b->enough; /* (false without an error: stop) */
}

/* The rows of UNIONs of which only the first is wanted (LIMIT 1, a scalar
 * subquery) need no order and no DISTINCT: SQLite makes them UNION ALL,
 * and so the first core that has a row gives it. Not for a LIMIT that is
 * an expression, nor when the last operator is another one (3.55). */
static bool first_row_only(const Select *w, const RowSink *sink) {
    if (w->norder || w->offset) return false;
    const Expr *l = w->limit;
    while (l && l->kind == EX_UNARY && l->op == OP_POS) l = l->a;
    if (l ? l->kind != EX_LITERAL || l->bound || l->truefalse || l->lit.type != VT_INT || l->lit.u.i != 1 : !sink->one) return false;
    CompoundOp last = CO_UNION_ALL;
    for (const Select *c = w->compound; c->next; c = c->next) {
        last = c->next_op;
        if (last != CO_UNION && last != CO_UNION_ALL) return false;
    }
    return last == CO_UNION;
}

static const char *op_name(CompoundOp op) {
    switch (op) {
    case CO_UNION: return "UNION";
    case CO_UNION_ALL: return "UNION ALL";
    case CO_INTERSECT: return "INTERSECT";
    case CO_EXCEPT: return "EXCEPT";
    }
    return "UNION";
}

/* The key of a row for UNION/INTERSECT/EXCEPT: texts as their columns'
 * collations see them (NOCASE: 'A' = 'a'). */
void compound_key(StrBuf *key, Arena *a, const Value *r, int ncols, const int *colls, bool any) {
    if (!any) {
        distinct_key(key, r, ncols);
        return;
    }
    Value tmp[64], *k = ncols <= 64 ? tmp : arena_alloc_raw(a, sizeof(Value) * (size_t)ncols);
    for (int i = 0; i < ncols; i++) k[i] = value_coll_key(a, r[i], colls[i]);
    distinct_key(key, k, ncols);
}

/* acc = acc op rb. UNION, INTERSECT and EXCEPT give distinct rows, in
 * ascending order of all columns as SQLite's; UNION ALL appends. */
static void combine(RowBuf *acc, RowBuf *rb, CompoundOp op, const int *colls) {
    const size_t na = acc->rows.len, nb = rb->rows.len;
    vec_reserve(&acc->rows, na + nb + 1);
    if (op == CO_UNION_ALL) {
        if (nb) memcpy(acc->rows.items + na, rb->rows.items, sizeof *acc->rows.items * nb);
        acc->rows.len = na + nb;
        return;
    }
    const SetOrder o = {acc->ncols, colls};
    const size_t left = rows_to_set(&o, acc->rows.items, na), right = rows_to_set(&o, rb->rows.items, nb);
    Value **out = xmalloc(sizeof *out * (left + right + 1));
    acc->rows.len = rows_merge(&o, op, acc->rows.items, left, rb->rows.items, right, out);
    if (acc->rows.len) memcpy(acc->rows.items, out, sizeof *out * acc->rows.len);
    free(out);
}

static bool alike(const char *a, const char *b) { return ascii_casecmp_n(a, strlen(a), b, strlen(b)) == 0; }

bool expr_alike(const Expr *x, const Expr *y) {
    if (!x || !y) return x == y;
    if (x->kind != y->kind || x->op != y->op || x->negated != y->negated || x->glob != y->glob || x->cast_aff != y->cast_aff ||
        x->nargs != y->nargs || x->distinct != y->distinct || x->star_arg != y->star_arg || x->sub != y->sub || x->win || y->win ||
        x->nagg_order || y->nagg_order) {
        return false;
    }
    if (x->kind == EX_LITERAL) return x->lit.type == y->lit.type && value_compare(x->lit, y->lit) == 0;
    if (x->kind == EX_COLUMN && x->table && y->table && !alike(x->table, y->table)) return false;
    if (x->kind == EX_LOOKUP && !dim_same(x->dim, y->dim)) return false;
    if ((x->name || y->name) && (!x->name || !y->name || !alike(x->name, y->name))) return false;
    if (!expr_alike(x->a, y->a) || !expr_alike(x->b, y->b) || !expr_alike(x->c, y->c)) return false;
    for (int i = 0; i < x->nargs; i++) {
        if (!expr_alike(x->args[i], y->args[i])) return false;
    }
    return true;
}

/* The result column of core c that an ORDER BY term names, as SQLite
 * looks for it: by an alias, then by the same expression; -1: none. */
static int core_column(const Select *c, const Expr *e) {
    for (int i = 0; i < c->ncols && i < c->nres && e->kind == EX_COLUMN && !e->table; i++) {
        if (c->cols[i].e->kind == EX_STAR) break; /* (numbers differ from here on; no alias before it matched) */
        if (c->cols[i].alias && alike(c->cols[i].alias, e->name)) return i;
    }
    for (int i = c->ncols - 1, k = c->nres - 1; i >= 0 && k >= 0 && e->kind == EX_COLUMN && !e->table; i--, k--) {
        if (c->cols[i].e->kind == EX_STAR) break; /* (those after the last * from the end) */
        if (c->cols[i].alias && alike(c->cols[i].alias, e->name)) return k;
    }
    for (int i = 0; c->res && i < c->nres; i++) {
        const Expr *x = c->res[i]->kind == EX_COLLATE ? c->res[i]->a : c->res[i];
        if (expr_alike(e, x)) return i;
    }
    return -1;
}

/* ORDER BY terms of a compound name result columns: a number, a name of
 * the first core's result, or what a core (the leftmost that has it) calls
 * or computes it. */
bool compound_terms(const Select *w, int ncols, const char *const *names, int *ref, DbError *err) {
    for (int i = 0; i < w->norder; i++) {
        const Expr *e = w->order[i].e;
        if (e->kind == EX_COLLATE) e = e->a; /* (ORDER BY 1 COLLATE NOCASE) */
        ref[i] = -1;
        int64_t num;
        if (term_number(e, &num)) {
            if (num < 1 || num > ncols) {
                return db_error(err, "syntax_error", e->off,
                                "%d%s ORDER BY term out of range - should be between 1 and %d", i + 1,
                                i == 0 ? "st" : i == 1 ? "nd" : i == 2 ? "rd" : "th", ncols);
            }
            ref[i] = (int)num - 1;
        } else if (e->kind == EX_COLUMN) {
            for (int c = 0; c < ncols && ref[i] < 0; c++) {
                const char *n = names[c];
                if (!e->table && ascii_casecmp_n(n, strlen(n), e->name, strlen(e->name)) == 0) ref[i] = c;
            }
        }
        for (const Select *c = w->compound; c && ref[i] < 0; c = c->next) ref[i] = core_column(c, e);
        if (ref[i] >= ncols) ref[i] = -1;
        if (ref[i] < 0) {
            return db_error(err, "syntax_error", e->off,
                            "%d%s ORDER BY term does not match any column in the result set", i + 1,
                            i == 0 ? "st" : i == 1 ? "nd" : i == 2 ? "rd" : "th");
        }
    }
    return true;
}

/* ---- the first rows of a compound ----
 * … UNION ALL … ORDER BY day DESC LIMIT 20: the first 20 of all are among
 * the first 20 of each core, so each is run with that ORDER BY and LIMIT
 * (and may find them through an index). With a UNION after or before a
 * core its rows may be made DISTINCT, and rows equal in the ORDER BY come
 * in the order of all columns. Not when a column has another collation in
 * a core than in the compound. */
typedef struct CoreWas {
    OrderTerm *order;
    int norder;
    Expr *limit;
    bool distinct;
} CoreWas;

static int core_coll(const Select *c, int i) { return c->res && i < c->nres ? expr_own_collation(c->res[i]) : -1; }

/* Per column the collation that UNION, EXCEPT and the order use: that of
 * the leftmost core whose column has one. */
int *compound_colls(const Select *core, int ncols, Arena *a) {
    int *colls = arena_alloc(a, sizeof(int) * (size_t)(ncols > 0 ? ncols + 1 : 1));
    for (int i = 0; i < ncols; i++) {
        int k = -1;
        for (const Select *c = core; c && k < 0; c = c->next) k = core_coll(c, i);
        if (k > 0) colls[i] = k;
    }
    return colls;
}

static Expr *number(Arena *a, int64_t n) {
    Expr *e = arena_alloc(a, sizeof *e);
    e->kind = EX_LITERAL;
    e->lit = v_int(n);
    return e;
}

/* How many rows LIMIT and OFFSET need, 0: not known or all. */
static size_t rows_needed(Db *db, const Select *w) {
    enum { MOST = 1 << 20 };
    DbError scratch = {0};
    EvalCtx ctx;
    eval_ctx_for(&ctx, db, NULL, &scratch);
    int64_t limit, offset = 0;
    if (!w->limit || !eval_limit(&ctx, w->limit, &limit) || (w->offset && !eval_limit(&ctx, w->offset, &offset))) return 0;
    if (offset < 0) offset = 0;
    return limit <= 0 || limit > MOST || offset > MOST ? 0 : (size_t)(limit + offset);
}

/* Gives w's cores the ORDER BY and LIMIT; was[i]: what core i had. False:
 * they stay as they are. */
static bool limit_cores(Db *db, Select *w, size_t need, bool typed, EvalCtx *outer, CoreWas *was) {
    Arena *a = &db->stmt_arena;
    int ops = 0, last_union = -1, n = 0;
    for (const Select *c = w->compound; c; c = c->next, n++) {
        if (c->nvalues || c->compound || c->norder || c->limit) return false;
        if (!c->next) break;
        if (c->next_op != CO_UNION && c->next_op != CO_UNION_ALL) return false;
        if (c->next_op == CO_UNION) last_union = ops;
        ops++;
    }
    /* a dry run binds the cores: the names and collations of their columns */
    DbError scratch = {0};
    RowBuf names = {.a = a, .ncols = -1, .op = "UNION"};
    bool ok = true;
    db->dry++;
    for (Select *c = w->compound; c && ok; c = c->next) {
        RowSink sink = {.begin = buf_begin, .row = buf_row, .ud = &names, .err = &scratch, .typed = typed};
        ok = run_select(db, c, &sink, &scratch, outer);
    }
    db->dry--;
    vec_free(&names.rows);
    int *ref = arena_alloc(a, sizeof(int) * (size_t)(w->norder + 1));
    if (!ok || names.ncols <= 0 || !compound_terms(w, names.ncols, names.names, ref, &scratch)) return false; /* (the real run reports it) */
    const int *colls = compound_colls(w->compound, names.ncols, a);
    for (const Select *c = w->compound; c; c = c->next) {
        if (!c->res || c->nres != names.ncols) return false;
        for (int i = 0; i < names.ncols; i++) {
            if ((core_coll(c, i) > 0 ? core_coll(c, i) : 0) != colls[i]) return false;
        }
    }
    for (int t = 0; t < w->norder; t++) {
        if (w->order[t].e->kind == EX_COLLATE && w->order[t].e->coll != colls[ref[t]]) return false;
    }
    int norder = w->norder;
    int *by_col = arena_alloc(a, sizeof(int) * (size_t)(w->norder + names.ncols + 1)); /* the terms' columns, then all others */
    for (int t = 0; t < w->norder; t++) by_col[t] = ref[t];
    for (int col = 0; last_union >= 0 && col < names.ncols; col++) {
        bool named = false;
        for (int t = 0; t < w->norder; t++) named = named || ref[t] == col;
        if (!named) by_col[norder++] = col;
    }
    int i = 0;
    for (Select *c = w->compound; c; c = c->next, i++) {
        was[i] = (CoreWas){c->order, c->norder, c->limit, c->distinct};
        OrderTerm *by = arena_alloc(a, sizeof *by * (size_t)norder);
        for (int t = 0; t < norder; t++) {
            if (t < w->norder) by[t] = w->order[t];
            by[t].e = number(a, by_col[t] + 1);
        }
        c->order = by;
        c->norder = norder;
        c->limit = number(a, (int64_t)need);
        c->distinct = c->distinct || (last_union >= 0 && i <= last_union + 1); /* (a UNION at or after it) */
    }
    return true;
}

static void cores_back(Select *w, const CoreWas *was) {
    for (Select *c = w->compound; c; c = c->next, was++) {
        c->order = was->order;
        c->norder = was->norder;
        c->limit = was->limit;
        c->distinct = was->distinct;
    }
}

static bool all_appended(const Select *w) {
    for (const Select *c = w->compound; c->next; c = c->next) {
        if (c->next_op != CO_UNION_ALL) return false;
    }
    return true;
}

static bool finish(Db *db, Arena *a, Select *w, RowBuf *acc, const int *colls, RowSink *sink, DbError *err) {
    EvalCtx ctx;
    eval_ctx_for(&ctx, db, NULL, err);
    int64_t limit = -1, offset = 0;
    if (w->limit && !eval_limit(&ctx, w->limit, &limit)) return false;
    if (w->offset && !eval_limit(&ctx, w->offset, &offset)) return false;
    if (offset < 0) offset = 0;
    size_t n = acc->rows.len;
    SortRow *rows = arena_alloc_raw(a, sizeof(SortRow) * (n + 1));
    for (size_t i = 0; i < n; i++) rows[i].vals = acc->rows.items[i];
    if (w->norder) {
        int *ref = arena_alloc(a, sizeof(int) * (size_t)(w->norder + 1));
        if (!compound_terms(w, acc->ncols, acc->names, ref, err)) return false;
        for (size_t i = 0; i < n; i++) {
            rows[i].keys = arena_alloc_raw(a, sizeof(Value) * (size_t)(w->norder + 1));
            for (int t = 0; t < w->norder; t++) rows[i].keys[t] = rows[i].vals[ref[t]];
        }
        /* a term sorts by its result column's collation unless it has its own COLLATE */
        OrderTerm *terms = arena_alloc(a, sizeof(OrderTerm) * (size_t)(w->norder + 1));
        for (int t = 0; t < w->norder; t++) {
            terms[t] = w->order[t];
            if (terms[t].e && terms[t].e->kind != EX_COLLATE) {
                Expr *x = arena_alloc(a, sizeof(Expr));
                x->coll = colls[ref[t]];
                terms[t].e = x;
            }
        }
        sort_rows(rows, n, terms, w->norder);
    }
    sink->aff = acc->aff;
    bool begun = sink->begin(sink, acc->ncols, acc->names);
    sink->aff = NULL;
    if (!begun) return false;
    int64_t produced = 0;
    for (size_t i = (size_t)offset; i < n && limit != 0; i++) {
        if (!sink->row(sink, rows[i].vals)) return false;
        if (limit > 0 && ++produced >= limit) break;
    }
    return true;
}

/* An expression's affinity; own: those of a recursion's columns, which it
 * may show (OWN_COLUMN). */
static int known_aff(const Expr *e, const int *own) {
    const int aff = expr_affinity_of(e);
    return aff >= OWN_COLUMN ? own[aff - OWN_COLUMN] : aff;
}

/* … a column of that affinity gives */
static int column_kinds(int aff) { return num_aff(aff) ? 5 : aff == AFF_TEXT ? 6 : 7; }

/* What kinds of values an expression gives, as SQLite's
 * sqlite3ExprDataType: 1 numbers, 2 text, 4 blobs. */
static int data_kinds(const Expr *e, const int *own) {
    while (e) {
        if (e->as_col) return column_kinds(known_aff(e, own)); /* (what a folded subquery's column was made of) */
        switch (e->kind) {
        case EX_COLLATE: e = e->a; continue;
        case EX_UNARY:
            if (e->op != OP_POS) return 1;
            e = e->a;
            continue;
        case EX_LITERAL:
            if (e->bound && !e->folded) return 7; /* (a parameter) */
            return e->lit.type == VT_NULL ? 0 : e->lit.type == VT_TEXT ? 2 : e->lit.type == VT_BLOB ? 4 : 1;
        case EX_BINARY: return e->op == OP_CONCAT ? 6 : e->op == OP_PTR || e->op == OP_PTR2 ? 7 : 1;
        case EX_FUNC:
        case EX_FTS_AUX: return 7;
        case EX_COLUMN:
        case EX_SUBQUERY:
        case EX_CAST: return column_kinds(known_aff(e, own));
        case EX_CASE: {
            int r = 0;
            for (int i = 1; i < e->nargs; i += 2) r |= data_kinds(e->args[i], own);
            return r | data_kinds(e->b, own);
        }
        default: return 1;
        }
    }
    return 0;
}

/* A subquery's or view's column types over a compound, as SQLite gives them
 * (sqlite3SubqueryColumnTypes): the first core's column affinity (or of
 * the first core with one), BLOB when another core can give numbers to a
 * text column or text to a numeric one; the type the first core's column
 * was declared with when its affinity is that one, else a name for it.
 * affs: the affinities. (In a recursion, cte.c, a core may show one of the
 * compound's own columns: as far as it is known by then.) */
static const char **compound_types(const Select *first, const char *const *decl0, int ncols, int *affs, Arena *a) {
    const char **types = arena_alloc(a, sizeof(char *) * (size_t)(ncols + 1));
    for (int i = 0; i < ncols; i++) {
        for (int k = i; k < ncols; k++) affs[k] = -1;
        const Select *s = first;
        const Expr *e0 = s->res && i < s->nres ? s->res[i] : NULL;
        int aff = e0 ? known_aff(e0, affs) : -1, m = 0;
        while (aff < 0 && s->next && s->res && i < s->nres) {
            m |= data_kinds(s->res[i], affs);
            s = s->next;
            aff = s->res && i < s->nres ? known_aff(s->res[i], affs) : -1;
        }
        affs[i] = aff;
        bool flex = false;
        if ((aff == AFF_TEXT || num_aff(aff)) && (s->next || s != first)) {
            for (const Select *r = s->next; r; r = r->next) m |= r->res && i < r->nres ? data_kinds(r->res[i], affs) : 7;
            if (aff == AFF_TEXT && (m & 1)) aff = AFF_NONE;
            else if (num_aff(aff) && (m & 2)) aff = AFF_NONE;
            flex = num_aff(aff) && e0 && e0->kind == EX_CAST;
            if (flex) aff = AFF_NUMERIC;
        }
        affs[i] = aff;
        const char *t = decl0 && decl0[i] && *decl0[i] ? decl0[i] : NULL;
        if (!t || aff < 0 || (int)affinity_of_type(t) != aff || flex) {
            t = aff == AFF_NUMERIC || flex ? "NUM" : aff == AFF_NONE ? "BLOB" : aff == AFF_INTEGER ? "INT"
                : aff == AFF_REAL ? "REAL" : aff == AFF_TEXT ? "TEXT" : "";
        }
        types[i] = t;
    }
    return types;
}

void compound_affinities(const Select *first, int ncols, int *affs, Arena *a) { compound_types(first, NULL, ncols, affs, a); }

static bool run_cores(Db *db, Select *w, size_t need, bool again, RowSink *sink, DbError *err, EvalCtx *outer);

/* A correlated compound runs again, but its cores bind once more only: from
 * the third run on they are as they were (select_ready). Not the cores as
 * bound with a LIMIT or an ORDER BY of this run. */
static void cores_later(Db *db, Select *w) {
    if (!w->correlated || w->nctes || db->dry || db->plan) return;
    for (const Select *c = w->compound; c; c = c->next) {
        if (c->part_again || c->compound) return;
    }
    for (Select *c = w->compound; c; c = c->next) {
        c->part_again = true;
        c->ready = NULL;
        c->plan = NULL;
    }
}

bool compound_again(Db *db, Select *w, RowSink *sink, DbError *err, EvalCtx *outer) {
    db->rerun = NULL;
    size_t need = first_row_only(w, sink) ? 1 : !w->norder && all_appended(w) ? rows_needed(db, w) : 0;
    if (!w->norder && !w->limit && !w->offset && all_appended(w) && (sink->one || sink->few)) need = 1;
    return run_cores(db, w, need, true, sink, err, outer);
}

bool run_compound(Db *db, Select *w, RowSink *sink, DbError *err, EvalCtx *outer) {
    const bool one = first_row_only(w, sink), appended = !w->norder && all_appended(w);
    size_t need = one ? 1 : db->dry ? 0 : rows_needed(db, w);
    if (appended && !db->dry && !w->limit && !w->offset && (sink->one || sink->few)) need = 1; /* (EXISTS, a scalar subquery) */
    if (appended && need && !(outer && w->correlated)) { /* (each core knows, too, that a few rows will do) */
        for (Select *c = w->compound; c; c = c->next) {
            if (!c->values && !c->compound && !c->limit) c->limit = number(&db->stmt_arena, (int64_t)need), c->limit->bound = true;
        }
        const bool ok = run_cores(db, w, need, false, sink, err, outer);
        for (Select *c = w->compound; c; c = c->next) {
            if (c->limit && c->limit->bound) c->limit = NULL;
        }
        cores_later(db, w);
        return ok;
    }
    if (one || !need || appended) {
        const bool ok = run_cores(db, w, need, false, sink, err, outer);
        cores_later(db, w);
        return ok;
    }
    int n = 0;
    for (const Select *c = w->compound; c; c = c->next) n++;
    CoreWas *was = arena_alloc(&db->stmt_arena, sizeof *was * (size_t)n);
    const bool given = !(outer && w->correlated) && limit_cores(db, w, need, sink->typed, outer, was);
    const bool ok = run_cores(db, w, 0, false, sink, err, outer);
    if (given) cores_back(w, was);
    cores_later(db, w);
    return ok;
}

/* As SQLite counts them: UNION and UNION ALL give both sides' rows,
 * EXCEPT and INTERSECT the right one's; it sees a LIMIT on UNION ALL. */
static short cores_expected(const Select *w) {
    const Select *c = w->compound;
    short e = c->expected;
    CompoundOp op = CO_UNION;
    for (; c->next; c = c->next) {
        op = c->next_op;
        e = op == CO_UNION || op == CO_UNION_ALL ? expected_sum(e, c->next->expected) : c->next->expected;
    }
    return op == CO_UNION_ALL ? expected_limit(e, w->limit) : e;
}

/* need: the first so many rows of the cores one after another are the
 * result (0: all are combined as their operators say). */
static bool run_cores(Db *db, Select *w, size_t need, bool again, RowSink *sink, DbError *err, EvalCtx *outer) {
    Arena *a = again ? &db->run_arena : &db->stmt_arena;
    RowBuf acc = {.a = a, .ncols = -1, .op = "UNION", .enough = need};
    RowSink ask = {.begin = buf_begin, .row = buf_row, .ud = &acc, .err = err, .typed = sink->typed};
    Select *core = w->compound;
    int sets = 0, at = 0; /* the cores up to the one behind the last operator that is no UNION ALL: equal rows count once */
    for (const Select *c = core; c->next && !need; c = c->next) {
        at++;
        if (c->next_op != CO_UNION_ALL) sets = at + 1;
    }
    for (Select *c = core; c && sets > 0; c = c->next, sets--) c->as_set = 2;
    if (again) db->rerun = core;
    bool ok = run_select(db, core, &ask, err, outer) || (acc.rows.len && !err->set);
    size_t have = acc.rows.len;
    w->correlated |= core->correlated;
    if (!again) outer_merge(w, core, a);
    /* every core runs first: the columns' collations (for UNION, INTERSECT,
     * EXCEPT and the order) come from the leftmost core that has one */
    VEC(RowBuf) bufs = {0};
    for (Select *c = core; ok && c->next; c = c->next) {
        Select *right = c->next;
        RowBuf rb = {.a = a, .ncols = acc.ncols, .names = acc.names, .op = op_name(c->next_op), .off = c->next->off, .aff = acc.aff};
        RowSink rsk = {.begin = buf_begin, .row = buf_row, .ud = &rb, .err = err, .typed = sink->typed};
        const bool full = need && have >= need;
        rb.enough = need && !full ? need - have : 0;
        if (again && full) break; /* (it is bound) */
        if (again) db->rerun = right;
        db->dry += full; /* (it only binds then) */
        ok = run_select(db, right, &rsk, err, outer) || (rb.rows.len && !err->set);
        db->dry -= full;
        have += rb.rows.len;
        w->correlated |= right->correlated;
        if (!again) outer_merge(w, right, a);
        vec_push(&bufs, rb);
    }
    int *colls = compound_colls(core, ok ? acc.ncols : 0, a);
    const char **types = NULL;
    int *own = arena_alloc(a, sizeof(int) * (size_t)(acc.ncols > 0 ? acc.ncols + 1 : 1)); /* the columns' collations outside: the first core's */
    if (ok && acc.ncols > 0) {
        types = compound_types(w->compound, acc.decl0, acc.ncols, acc.aff, a);
        for (const Select *c = w->compound; c; c = c->next) { /* (VALUES of two rows or more: compared as they are) */
            for (int i = 0; c->nvalues > 1 && i < acc.ncols; i++) acc.aff[i] = AFF_NONE;
        }
        for (int i = 0; i < acc.ncols; i++) own[i] = core->res && i < core->nres ? expr_own_collation(core->res[i]) : -1;
    }
    size_t b = 0;
    bool distinct = false, appended = false; /* a UNION, INTERSECT or EXCEPT; a UNION ALL after it */
    for (; core->next && b < bufs.len; core = core->next, b++) {
        if (ok) combine(&acc, &bufs.items[b], need ? CO_UNION_ALL : core->next_op, colls);
        vec_free(&bufs.items[b].rows);
        appended = distinct && core->next_op == CO_UNION_ALL;
        distinct = !need && (distinct || core->next_op != CO_UNION_ALL);
    }
    vec_free(&bufs);
    /* with any of them SQLite merges sorted inputs: all rows come in order
     * of all columns, also as the ties of an ORDER BY (3.55) */
    if (ok && appended) rows_sort(&(SetOrder){acc.ncols, colls}, acc.rows.items, acc.rows.len);
    /* SQLite: a compound subquery compares with its rightmost core's affinity */
    w->res0 = core->res0;
    w->res = core->res;
    w->nres = core->nres;
    sink->types = types;
    sink->colls = own;
    if (ok) ok = finish(db, a, w, &acc, colls, sink, err);
    sink->types = NULL;
    sink->colls = NULL;
    vec_free(&acc.rows);
    if (ok && sink->typed && !w->expected) w->expected = cores_expected(w);
    return ok;
}
