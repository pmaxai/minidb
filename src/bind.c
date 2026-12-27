/* Name binding: see exec_int.h. */
#include "exec_int.h"
#include "fold_int.h"
#include "aggregate.h"
#include "functions.h"
#include "fts_query.h"

#include <stdio.h>
#include <string.h>

bool is_rowid_name(const char *n) {
    size_t len = strlen(n);
    return ascii_casecmp_n(n, len, "rowid", 5) == 0 || ascii_casecmp_n(n, len, "oid", 3) == 0 ||
           ascii_casecmp_n(n, len, "_rowid_", 7) == 0 || strcmp(n, OWN_ROWID) == 0;
}

bool names_rowid(const Table *t, const char *n) { return is_rowid_name(n) && (!t->norowid || strcmp(n, OWN_ROWID) == 0); }

static bool same_name(const char *a, const char *b) {
    return ascii_casecmp_n(a, strlen(a), b, strlen(b)) == 0;
}

void column_list_hint(DbError *err, const Table *t, const char *want) {
    NameHint h;
    name_hint_init(&h, want);
    for (int i = 0; i < t->ncols; i++) name_hint_add(&h, t->cols[i].name);
    char what[160];
    snprintf(what, sizeof what, "columns of %s", t->name);
    name_hint_set(&h, err, what);
}

void source_list_hint(DbError *err, const Source *s, const char *want) {
    if (!s->flat) {
        column_list_hint(err, s->t, want);
        return;
    }
    NameHint h;
    name_hint_init(&h, want);
    for (int i = 0; i < s->flat->ncols; i++) name_hint_add(&h, s->flat->names[i]);
    char what[160];
    snprintf(what, sizeof what, "columns of %s", *s->flat->name ? s->flat->name : "(subquery)");
    name_hint_set(&h, err, what);
}

bool source_named(const Source *s, const char *table) {
    if (s->part) return false;
    if (s->flat) return *s->flat->name && same_name(s->flat->name, table);
    if (!s->from) return same_name(s->name, table);
    for (int c = 0; c < s->t->ncols; c++) {
        if (s->from[c] && same_name(s->from[c], table)) return true;
    }
    return false;
}

int source_column(const Source *s, const char *table, const char *name, int at) {
    if (s->part || (s->flat && table && !source_named(s, table))) return -1;
    for (int c = at; s->flat && c < s->flat->ncols; c++) {
        if (same_name(s->flat->names[c], name)) return c;
    }
    if (s->flat) return -1;
    if (!s->from) {
        if (at > 0 || (table && !same_name(s->name, table))) return -1;
        const int c = table_find_column(s->t, name);
        return c >= 0 && !table && s->hidden && s->hidden[c] ? -1 : c;
    }
    for (int c = at; c < s->t->ncols; c++) {
        if (table ? !s->from[c] || !same_name(s->from[c], table) : s->hidden[c] || (s->merged && s->merged[c])) continue;
        if (s->kind[c] == NEST_ROWID ? is_rowid_name(name) : same_name(s->t->cols[c].name, name)) return c;
    }
    return -1;
}

/* Every column visible in the FROM list (several tables). */
static void source_columns_hint(DbError *err, const SourceList *sl, const char *want) {
    NameHint h;
    name_hint_init(&h, want);
    for (int k = 0; k < sl->n; k++) {
        const Source *s = &sl->src[k];
        for (int c = 0; !s->part && c < (s->flat ? s->flat->ncols : s->t->ncols); c++) {
            if (s->hidden && s->hidden[c]) continue;
            const char *name = s->flat ? s->flat->names[c] : s->t->cols[c].name;
            bool dup = false; /* the same name in an earlier table */
            for (int j = 0; j < k && !dup; j++) dup = source_column(&sl->src[j], NULL, name, 0) >= 0;
            if (!dup) name_hint_add(&h, name);
        }
    }
    name_hint_set(&h, err, "columns available here");
}

/* No table of FROM is called want: what they are called (and the columns
 * of the one that is meant: its table's name is want, or the closest). */
static void table_names_hint(DbError *err, const SourceList *sl, const char *want, const char *column) {
    NameHint h;
    name_hint_init(&h, want);
    const Source *meant = NULL;
    for (int k = 0; sl && k < sl->n; k++) {
        const Source *s = &sl->src[k];
        const char *name = s->flat ? s->flat->name : s->name;
        if (s->part || s->from || !name || !*name) continue;
        name_hint_add(&h, name);
        if (!meant && !s->flat && same_name(s->t->name, want)) meant = s;
    }
    if (meant) {
        db_error_hint(err, "table %s has the alias %s here: %s.%s", want, meant->name, meant->name, column);
        return;
    }
    for (int k = 0; sl && k < sl->n && h.nbest; k++) {
        const Source *s = &sl->src[k];
        const char *name = s->flat ? s->flat->name : s->name;
        if (!s->part && !s->from && name && same_name(name, h.best[0])) meant = s;
    }
    if (!meant && sl && sl->n == 1) meant = &sl->src[0];
    DbError tables = {0}, columns = {0};
    name_hint_set(&h, &tables, "tables in FROM");
    if (meant) source_list_hint(&columns, meant, column);
    else if (sl && sl->n) source_columns_hint(&columns, sl, column);
    if (tables.hint[0] || columns.hint[0]) db_error_hint(err, "%.200s%s%.300s", tables.hint, tables.hint[0] && columns.hint[0] ? "; " : "", columns.hint);
}

/* A name that is not a column may name a result column alias (SQLite
 * allows this in WHERE, GROUP BY and HAVING): the node becomes a copy of
 * the aliased, already bound expression. */
static bool bind_alias(Expr *e, const BindScope *sc) {
    if (e->table) return false;
    for (int i = 0; i < sc->nalias; i++) {
        const char *al = sc->aliases[i].alias;
        if (al && same_name(al, e->name)) {
            *e = *sc->aliases[i].e;
            return true;
        }
    }
    return false;
}

/* Points e at column c (-1 = rowid) of source k. */
static void bind_to(Expr *e, const SourceList *sl, int k, int c) {
    const Source *s = &sl->src[k];
    if (name_probe && s->t == name_probe->t && !e->star) {
        const bool itself = e->table && same_name(s->name, s->t->name); /* (t.x, no alias) */
        if (name_probe->col >= 0 ? c == name_probe->col : itself) vec_push(&name_probe->places, e->off);
    }
    if (c < 0) {
        e->col = sl->n == 1 ? -1 : s->base + s->t->ncols;
        e->aff = AFF_INTEGER;
        if (*e->name != *OWN_ROWID) e->name = s->t->ipk >= 0 ? s->t->cols[s->t->ipk].name : "rowid"; /* (as SQLite names it) */
        return;
    }
    if (s->used && c != s->t->ipk) s->used[c] = true;
    e->col = sl->n == 1 ? c : s->base + c;
    e->aff = col_cmp_aff(s->t, c);
    e->coll = s->t->cols[c].coll;
    e->name = s->t->cols[c].name; /* the table's spelling, as SQLite reports it */
}

/* Is name the rowid of s? A subquery's, WITH table's or view's rows have none. */
static bool has_rowid(const Source *s, const char *name) { return !s->part && !s->flat && !s->t->auto_index && names_rowid(s->t, name); }

/* "ambiguous column name" with the sources that have the column as hint. */
static bool ambiguous(Expr *e, const SourceList *sl, DbError *err) {
    db_error(err, "ambiguous_column", e->off, "ambiguous column name: %s", e->name);
    char buf[300];
    size_t o = 0;
    for (int k = 0; k < sl->n && o < sizeof buf - 80; k++) {
        const Source *s = &sl->src[k];
        if (s->from) {
            for (int c = -1; (c = source_column(s, NULL, e->name, c + 1)) >= 0 && o < sizeof buf - 80;) {
                if (s->from[c]) o += (size_t)snprintf(buf + o, sizeof buf - o, "%s%s.%s", o ? ", " : "", s->from[c], e->name);
            }
            continue;
        }
        if (source_column(s, NULL, e->name, 0) < 0 && !has_rowid(s, e->name)) continue;
        o += (size_t)snprintf(buf + o, sizeof buf - o, "%s%s.%s", o ? ", " : "", s->flat ? s->flat->name : s->name, e->name);
    }
    buf[o < sizeof buf ? o : sizeof buf - 1] = 0;
    db_error_hint(err, "qualify the name: %s", buf);
    return false;
}

/* Looks e up in sl: 1 = found (*kp, *cp; c = -1 for rowid), 0 = not
 * there, -1 = error (ambiguous, or t.x with t here but no column x). */
static int lookup(const SourceList *sl, Expr *e, int *kp, int *cp, DbError *err) {
    int n = sl ? sl->n : 0;
    if (e->table) {
        for (int k = 0; k < n; k++) {
            const Source *s = &sl->src[k];
            if (!source_named(s, e->table)) continue;
            int c = source_column(s, e->table, e->name, 0);
            if (c < 0 && (s->from || !has_rowid(s, e->name))) {
                db_error(err, "no_such_column", e->off, "no such column: %s.%s", e->table, e->name);
                source_list_hint(err, s, e->name);
                return -1;
            }
            /* the same name twice in FROM (no aliases): t.x is ambiguous,
             * unless USING merged x into the first */
            for (int k2 = k + 1; k2 < n; k2++) {
                const Source *s2 = &sl->src[k2];
                if (!source_named(s2, e->table)) continue;
                int c2 = source_column(s2, e->table, e->name, 0);
                if (c2 >= 0 && s2->hidden && s2->hidden[c2]) continue;
                db_error(err, "ambiguous_column", e->off, "ambiguous column name: %s.%s", e->table, e->name);
                db_error_hint(err, "%s appears more than once in FROM; give each an alias (%s AS a, %s AS b)",
                              e->table, e->table, e->table);
                return -1;
            }
            *kp = k;
            *cp = c;
            return 1;
        }
        return 0;
    }
    int hit_k = -1, hit_c = -1;
    for (int k = 0; k < n; k++) {
        const Source *s = &sl->src[k];
        int c = source_column(s, NULL, e->name, 0);
        if (c < 0) continue;
        if (hit_k >= 0 || (s->from && source_column(s, NULL, e->name, c + 1) >= 0)) return ambiguous(e, sl, err) ? 1 : -1;
        hit_k = k;
        hit_c = c;
    }
    if (hit_k < 0 && n >= 1 && is_rowid_name(e->name)) {
        for (int k = 0; k < n; k++) {
            if (!has_rowid(&sl->src[k], e->name) || sl->src[k].by_name) continue;
            if (hit_k >= 0) return ambiguous(e, sl, err) ? 1 : -1;
            hit_k = k;
        }
    }
    if (hit_k < 0) return 0;
    *kp = hit_k;
    *cp = hit_c;
    return 1;
}

static bool bind_rank(Expr *e, const BindScope *sc);

/* The USING column of a RIGHT / FULL JOIN named without a table: e
 * becomes coalesce(left, right), as in SQLite. */
static void using_coalesce(Expr *e, const SourceList *sl, int k, int c) {
    const Source *s = &sl->src[k];
    int rk = s->using_k[c] - 1, rc = s->using_c[c];
    Expr *l = arena_alloc(s->a, sizeof(Expr)), *r = arena_alloc(s->a, sizeof(Expr));
    *l = *e;
    bind_to(l, sl, k, c);
    *r = *e;
    bind_to(r, sl, rk, rc);
    e->kind = EX_FUNC;
    e->name = "coalesce";
    e->args = arena_alloc(s->a, sizeof(Expr *) * 3);
    e->args[0] = l;
    e->args[1] = r;
    e->nargs = 2;
    e->fdef = find_function("coalesce");
    e->konst = false;
    e->coll = l->coll;
}

/* e as column c of source k of the enclosing query e->depth levels out:
 * this query and the ones between depend on that one's row. */
static bool bind_outer(Expr *e, const BindScope *sc, int k, int c, DbError *err) {
    const EvalCtx *o = sc->outer;
    for (int d = 1; o && d < e->depth; d++) o = o->parent;
    const SourceList *sl = o ? o->scope : NULL;
    if (!sl || k >= sl->n) return db_error(err, "no_such_column", e->off, "no such column: %s", e->name); /* (norows.c binds a term alone) */
    bind_to(e, sl, k, c);
    if (e->as) e->name = e->as;
    o = sc->outer;
    for (int d = 0; d < e->depth; d++) { /* (d: levels between that query and this one) */
        Select *q = d ? o->sel : sc->sel;
        if (d) o = o->parent;
        if (!q) continue;
        q->correlated = true;
        outer_note(q, e, e->depth - d, sc->outer->arena);
    }
    return true;
}

/* A copy of x, of the result of query o `depth` levels out, whose columns
 * say whose they are; NULL: it has subqueries, aggregates or windows. */
static Expr *from_result(const Expr *x, const EvalCtx *o, int depth) {
    if (x->sub || x->win || x->rown || x->kind == EX_FTS_AUX || x->kind == EX_MATCH || (x->kind == EX_FUNC && aggregate_kind(x) != AGG_NONE)) return NULL;
    Expr *e = arena_alloc(o->arena, sizeof *e);
    *e = *x;
    if (x->kind == EX_COLUMN) {
        int d, k, c;
        if (x->star) { /* (0: of o itself) */
            e->star_depth += depth;
            return e;
        }
        if (!bind_find_outer(o, e, &d, &k, &c)) return NULL;
        const EvalCtx *of = o;
        for (int i = 1; i < d; i++) of = of->parent;
        const SourceList *sl = of->scope;
        if (sl->src[k].flat) return flat_column(sl->src[k].flat, c, e, e->off, e->end, depth + d - 1);
        e->star = c < 0 ? -1 : c + 1;
        e->star_src = k;
        e->star_depth = depth + d - 1;
        return e;
    }
    e->cache = NULL;
    if ((x->a && !(e->a = from_result(x->a, o, depth))) || (x->b && !(e->b = from_result(x->b, o, depth))) || (x->c && !(e->c = from_result(x->c, o, depth)))) return NULL;
    e->args = arena_alloc(o->arena, sizeof *e->args * (size_t)(x->nargs + 1));
    for (int i = 0; i < x->nargs; i++) {
        if (!(e->args[i] = from_result(x->args[i], o, depth))) return NULL;
    }
    return e;
}

/* e, in a subquery, may name a result column of the query o around it, as
 * bind_alias says; not in its result columns themselves. */
static bool outer_alias(Expr *e, const BindScope *sc, const EvalCtx *o, int depth) {
    const Select *q = o->sel;
    const ResultCol *rc = NULL;
    for (int i = 0; q && !e->table && i < q->ncols; i++) {
        const ResultCol *x = &q->cols[i];
        if (sc->sel && sc->sel->off >= x->e->off && sc->sel->off < x->e->end) return false;
        if (!rc && x->alias && x->e->kind != EX_STAR && same_name(x->alias, e->name)) rc = x;
    }
    Expr *y = rc ? from_result(rc->e, o, depth) : NULL;
    if (y) *e = *y, fold_no_number(e);
    return y;
}

static bool bind_column(Expr *e, const BindScope *sc, DbError *err) {
    int k, c;
    if (e->star) {
        k = e->star_src;
        c = e->star < 0 ? -1 : e->star - 1;
        e->depth = e->star_depth;
        if (e->depth) return bind_outer(e, sc, k, c, err);
        if (!e->table && sc->sl->src[k].using_k && sc->sl->src[k].using_k[c]) using_coalesce(e, sc->sl, k, c);
        else bind_to(e, sc->sl, k, c);
        if (e->as) e->name = e->as;
        return true;
    }
    if (e->table && bind_rank(e, sc)) return true;
    int r = lookup(sc->sl, e, &k, &c, err);
    if (r < 0) return false;
    if (r > 0 && sc->sl->src[k].flat) {
        *e = *flat_column(sc->sl->src[k].flat, c, e, e->off, e->end, 0);
        return bind_scoped(e, sc, err);
    }
    if (r > 0) {
        e->depth = 0;
        if (!e->table && c >= 0 && sc->sl->src[k].using_k && sc->sl->src[k].using_k[c]) {
            using_coalesce(e, sc->sl, k, c);
            return true;
        }
        bind_to(e, sc->sl, k, c);
        return true;
    }
    if (bind_rank(e, sc)) return true;
    if (bind_alias(e, sc)) return true;
    int depth = 1;
    for (const EvalCtx *o = sc->outer; o; o = o->parent, depth++) {
        r = lookup(o->scope, e, &k, &c, err);
        if (r < 0) return false;
        if (r == 0 && outer_alias(e, sc, o, depth)) return bind_scoped(e, sc, err);
        if (r == 0) continue;
        const SourceList *sl = o->scope;
        if (sl->src[k].flat) {
            *e = *flat_column(sl->src[k].flat, c, e, e->off, e->end, depth);
            return bind_scoped(e, sc, err);
        }
        e->depth = depth;
        return bind_outer(e, sc, k, c, err);
    }
    if (e->table) {
        db_error(err, "no_such_column", e->off, "no such column: %s.%s", e->table, e->name);
        table_names_hint(err, sc->sl, e->table, e->name);
        return false;
    }
    db_error(err, "no_such_column", e->off, "no such column: %s", e->name);
    if (sc->sl && sc->sl->n == 1) source_list_hint(err, &sc->sl->src[0], e->name);
    else if (sc->sl && sc->sl->n > 1) source_columns_hint(err, sc->sl, e->name);
    return false;
}

bool bind_find_outer(const EvalCtx *o, Expr *e, int *depth, int *k, int *c) {
    DbError scratch = {0};
    for (*depth = 1; o; o = o->parent, ++*depth) {
        const int r = o->scope ? lookup(o->scope, e, k, c, &scratch) : 0;
        if (r) return r > 0;
    }
    return false;
}

static bool no_such_window(const char *name, uint32_t off, DbError *err) {
    db_error(err, "syntax_error", off, "no such window: %s", name);
    db_error_hint(err, "define it after HAVING: WINDOW %s AS (PARTITION BY … ORDER BY …)", name);
    return false;
}

static const WindowSpec *named_window(const Select *q, const char *name) {
    for (int i = q ? q->nwin : 0; i-- > 0;) {
        if (same_name(q->win_names[i], name)) return q->win_specs[i];
    }
    return NULL;
}

/* (name …): w gets PARTITION BY and ORDER BY of the window it starts from. */
static bool window_base(const Select *q, WindowSpec *w, int depth, DbError *err) {
    if (!w->base || w->based) return true;
    const WindowSpec *found = named_window(q, w->base);
    if (!found || depth > q->nwin) return no_such_window(w->base, w->base_off, err); /* (or a circle of them) */
    WindowSpec b = *found;
    if (!window_base(q, &b, depth + 1, err)) return false;
    const char *what = w->npart ? "PARTITION clause" : b.norder && w->norder ? "ORDER BY clause" : b.frame ? "frame specification" : NULL;
    if (what) return db_error(err, "syntax_error", w->base_off, "cannot override %s of window: %s", what, w->base);
    w->part = b.part;
    w->npart = b.npart;
    if (b.norder) {
        w->order = b.order;
        w->norder = b.norder;
    }
    w->based = true;
    return true;
}

/* Window functions OVER (…) (names[]: ranking and value functions); the
 * window's terms and the arguments bind like the query's other
 * expressions. */
static bool bind_window(Expr *e, const BindScope *sc, DbError *err) {
    static const char *const names[] = {"row_number", "rank",  "dense_rank",  "percent_rank", "cume_dist", "ntile",
                                        "lag",        "lead",  "first_value", "last_value",   "nth_value"};
    static const int lo[] = {0, 0, 0, 0, 0, 1, 1, 1, 1, 1, 2}, hi[] = {0, 0, 0, 0, 0, 1, 3, 3, 1, 1, 2};
    int known = -1;
    for (int i = 0; i < 11; i++) {
        if (ascii_casecmp_n(e->name, strlen(e->name), names[i], strlen(names[i])) == 0) known = i;
    }
    AggKind ak = known < 0 ? aggregate_kind(e) : AGG_NONE; /* sum(x) OVER (…) and the other aggregates */
    if (ak != AGG_NONE) {
        if (!agg_check_args(e, ak, err)) return false;
        if (e->distinct) {
            db_error(err, "syntax_error", e->off, "DISTINCT is not supported for window functions");
            db_error_hint(err, "use %s(x) OVER (…) without DISTINCT, or a subquery", e->name);
            return false;
        }
    } else if (known < 0) {
        db_error(err, "no_such_function", e->off, "no such window function: %s", e->name);
        db_error_hint(err, "window functions: row_number(), rank(), dense_rank(), percent_rank(), cume_dist(), "
                           "ntile(n), lag(x[, n[, default]]), lead(…), first_value(x), last_value(x), nth_value(x, n)");
        return false;
    }
    if (ak == AGG_NONE && (e->nargs < lo[known] || e->nargs > hi[known] || e->star_arg)) {
        db_error(err, "wrong_argument_count", e->off, "wrong number of arguments to function %s()", e->name);
        if (hi[known] == 0) {
            db_error_hint(err, "%s() takes no arguments", e->name);
        } else if (lo[known] == hi[known]) {
            db_error_hint(err, "%s() takes %d argument%s", e->name, lo[known], lo[known] == 1 ? "" : "s");
        } else {
            db_error_hint(err, "%s() takes %d to %d arguments", e->name, lo[known], hi[known]);
        }
        return false;
    }
    for (int i = 0; i < e->nargs; i++) {
        if (!bind_scoped(e->args[i], sc, err)) return false;
    }
    if (e->win->ref) { /* OVER name: the query's WINDOW clause entry */
        const WindowSpec *found = named_window(sc->sel, e->win->ref);
        if (!found) return no_such_window(e->win->ref, e->win->ref_off, err);
        const char *ref = e->win->ref;
        uint32_t ref_off = e->win->ref_off;
        *e->win = *found;
        e->win->ref = ref; /* stays a reference: a re-bind copies again */
        e->win->ref_off = ref_off;
    }
    if (!window_base(sc->sel, e->win, 0, err)) return false;
    for (int i = 0; i < e->win->npart; i++) {
        if (!bind_scoped(e->win->part[i], sc, err)) return false;
    }
    for (int i = 0; i < e->win->norder; i++) {
        if (!bind_scoped(e->win->order[i].e, sc, err)) return false;
    }
    const WindowSpec *w = e->win;
    if (w->frame) { /* SQLite's checks of the frame */
        bool bad = w->fstart == FB_UNBOUNDED_FOLLOWING || w->fend == FB_UNBOUNDED_PRECEDING ||
                   (w->fstart == FB_FOLLOWING && (w->fend == FB_PRECEDING || w->fend == FB_CURRENT)) ||
                   (w->fstart == FB_CURRENT && w->fend == FB_PRECEDING);
        if (bad) {
            db_error(err, "syntax_error", w->frame_off, "unsupported frame specification");
            db_error_hint(err, "a frame goes from its start to its end: e.g. ROWS BETWEEN 2 PRECEDING AND CURRENT ROW");
            return false;
        }
        if (w->frame == FR_RANGE && w->norder != 1 &&
            (w->fstart == FB_PRECEDING || w->fstart == FB_FOLLOWING || w->fend == FB_PRECEDING || w->fend == FB_FOLLOWING)) {
            db_error(err, "syntax_error", w->frame_off, "RANGE with offset PRECEDING/FOLLOWING requires one ORDER BY expression");
            db_error_hint(err, "use ROWS or GROUPS, or order the window by one expression");
            return false;
        }
        if (!bind_expr(w->fstart_n, NULL, err) || !bind_expr(w->fend_n, NULL, err)) return false;
    }
    e->konst = false;
    return true;
}

/* The fts5 source that l names, or -1: by the hidden column that is called
 * as the table (docs MATCH …, f.docs MATCH … in FROM docs f), or by its
 * alias (f MATCH …, which SQLite does not take). With col: l may also be a
 * column of an fts5 source (*col set). */
static int fts_source(const Expr *l, const SourceList *sl, int *col) {
    int found = -1;
    if (col) *col = -1;
    for (int k = 0; sl && l->kind == EX_COLUMN && k < sl->n; k++) {
        const Source *s = &sl->src[k];
        if (!s->t->fts || (l->table && !same_name(s->name, l->table))) continue;
        if (same_name(s->name, l->name)) return k;
        const int c = table_find_column(s->t, l->name);
        if (col && c >= 0) {
            *col = c;
            return k;
        }
        if (same_name(s->t->name, l->name)) found = found == -1 ? k : -2; /* (of two: neither) */
    }
    return found < 0 ? -1 : found;
}

/* t MATCH q (or t = q): t names an fts5 table of this query; the left
 * side then reads that table's columns of the current row. col MATCH q
 * searches that column only. */
static bool bind_match(Expr *e, const BindScope *sc, DbError *err) {
    const SourceList *sl = sc->sl;
    int col;
    int k = e->negated ? -1 : fts_source(e->a, sl, &col);
    if (k < 0) {
        db_error(err, "syntax_error", e->off, "unable to use function MATCH in the requested context");
        db_error_hint(err, "MATCH needs the name of an fts5 table of the FROM list on its left (no NOT), "
                           "e.g. SELECT * FROM docs_fts WHERE docs_fts MATCH 'word'");
        return false;
    }
    Source *s = &sl->src[k];
    e->a->col = sl->n == 1 ? 0 : s->base;
    e->a->depth = 0;
    e->fts = &e->fts_store;
    e->fts->t = s->t;
    if (s->t->origin) s->t->matched = true;
    e->fts->off = e->b->off;
    e->fts->only_col = col;
    e->fts->joined = sl->n > 1;
    e->konst = false;
    if (s->match && s->match != e->fts && s->match->t == s->t) e->fts->and_prev = s->match;
    s->match = e->fts; /* for bm25(t) and rank (Source.match) */
    if (!bind_scoped(e->b, sc, err)) return false;
    if (e->b->kind == EX_LITERAL && e->b->lit.type == VT_TEXT) {
        /* a constant query is checked now, as SQLite does before reading
         * any row (an empty table reports 'a AND' too) */
        Arena a;
        arena_init(&a, 4096);
        bool ok = fts_query_parse(&a, e->b->lit.u.s, e->b->lit.n, s->t, e->b->off, err) != NULL;
        arena_free(&a);
        if (!ok) return false;
    }
    return true;
}

/* rank / t.rank where the fts5 source has no real column of that name:
 * its hidden rank column, bm25 with default weights (NULL without a
 * MATCH, as SQLite). */
static bool bind_rank(Expr *e, const BindScope *sc) {
    const SourceList *sl = sc->sl;
    if (!sl || !same_name(e->name, "rank")) return false;
    for (int k = 0; k < sl->n; k++) {
        Source *s = &sl->src[k];
        if (!s->t->fts || table_find_column(s->t, e->name) >= 0) continue;
        if (e->table && !same_name(s->name, e->table)) continue;
        e->kind = EX_FTS_AUX;
        e->fts_fn = FTS_FN_RANK;
        e->fts_w = s->rank_w ? s->rank_w : s->t->fts->rank_w;
        e->fts_slot = &s->match;
        e->fts_table = s->t;
        e->col = sl->n == 1 ? 0 : s->base;
        e->fts_join = sl->n > 1;
        e->depth = 0;
        e->konst = false;
        return true;
    }
    return false;
}

/* FTS_FN_* of a function over an fts5 table, 0 = not one. */
static int fts_function(const char *name) {
    return same_name(name, "bm25") ? FTS_FN_BM25 : same_name(name, "highlight") ? FTS_FN_HIGHLIGHT
           : same_name(name, "snippet") ? FTS_FN_SNIPPET : 0;
}

/* bm25(t [, weight per column…]), highlight(t, col, open, close) and
 * snippet(t, col, open, close, ellipsis, tokens): t names an fts5 source
 * of this query. */
static bool bind_fts_func(Expr *e, const BindScope *sc, DbError *err) {
    int fn = fts_function(e->name);
    int nargs = fn == FTS_FN_HIGHLIGHT ? 4 : fn == FTS_FN_SNIPPET ? 6 : 0;
    if (e->star_arg || (nargs ? e->nargs != nargs : e->nargs < 1)) {
        db_error(err, "wrong_argument_count", e->off, "wrong number of arguments to function %s()", e->name);
        db_error_hint(err, "%s",
                      fn == FTS_FN_HIGHLIGHT ? "highlight(t, column_number, open_text, close_text) takes 4 arguments"
                      : fn == FTS_FN_SNIPPET ? "snippet(t, column_number, open_text, close_text, ellipsis, max_tokens) "
                                               "takes 6 arguments; column -1 = any column"
                                             : "bm25(t [, w1, w2, …]) takes an fts5 table's name, then optional column weights");
        return false;
    }
    int k = sc->sl ? fts_source(e->args[0], sc->sl, NULL) : -1;
    if (k < 0) {
        db_error(err, "syntax_error", e->off, "unable to use function %s in the requested context", e->name);
        db_error_hint(err, "the first argument of %s() is the name of an fts5 table of the FROM list, "
                           "e.g. SELECT %s(docs_fts) FROM docs_fts WHERE docs_fts MATCH 'word'",
                      e->name, e->name);
        return false;
    }
    Source *s = &sc->sl->src[k];
    for (int i = 1; i < e->nargs; i++) {
        if (!bind_scoped(e->args[i], sc, err)) return false;
    }
    e->kind = EX_FTS_AUX;
    e->fts_fn = fn;
    e->fts_slot = &s->match;
    e->fts_table = s->t;
    e->col = sc->sl->n == 1 ? 0 : s->base;
    e->fts_join = sc->sl->n > 1;
    e->konst = false;
    return true;
}

bool bind_expr(Expr *e, const SourceList *sl, DbError *err) {
    BindScope sc = {sl, NULL, 0, NULL, NULL};
    return bind_scoped(e, &sc, err);
}

/* A column's collation, seen through CAST and unary + (-1: none). */
static int column_coll(const Expr *e) {
    while (e && (e->kind == EX_CAST || (e->kind == EX_UNARY && e->op == OP_POS))) e = e->a;
    return e && (e->kind == EX_COLUMN || e->of_row) ? e->coll : -1;
}

static int compare_collation3(const Expr *const ops[3]) {
    for (int i = 0; i < 3; i++) {
        if (ops[i] && ops[i]->has_coll) return ops[i]->coll;
    }
    for (int i = 0; i < 3; i++) {
        int c = column_coll(ops[i]);
        if (c >= 0) return c;
    }
    return COLL_BINARY;
}

int expr_own_collation(const Expr *e) {
    if (!e) return -1;
    if (e->has_coll) return e->coll;
    return column_coll(e);
}

int compare_collation(const Expr *l, const Expr *r) {
    const Expr *ops[3] = {l, r, NULL};
    return compare_collation3(ops);
}

/* SQLite's collation rules (sqlite3ExprCollSeq, sqlite3BinaryCompareCollSeq):
 * an explicit COLLATE flows up through any operator, the leftmost one
 * winning; a column's collation only through CAST and unary +. A
 * comparison uses an explicit COLLATE of its left operand, else of its
 * right, else the left's column collation, else the right's, else BINARY
 * (an IN list: only the left operand's). */
static void set_collation(Expr *e) {
    const Expr *kids[3] = {e->a, e->b, e->c};
    if (e->kind == EX_COLLATE) {
        e->has_coll = true;
        return;
    }
    if (e->kind == EX_COLUMN) return; /* (bind_to) */
    if ((e->kind == EX_BINARY && ((e->op >= OP_EQ && e->op <= OP_GE) || e->op == OP_IS || e->op == OP_ISNOT)) ||
        e->kind == EX_IN || e->kind == EX_BETWEEN) {
        const Expr *ops[3] = {e->a, e->kind == EX_IN ? NULL : e->b, e->kind == EX_BETWEEN ? e->c : NULL};
        if (e->kind == EX_BETWEEN) {
            e->coll_lo = (unsigned char)compare_collation(e->a, e->b);
            e->coll_hi = (unsigned char)compare_collation(e->a, e->c);
            e->coll = e->coll_lo ? e->coll_lo : e->coll_hi;
        } else {
            e->coll = compare_collation3(ops);
        }
        for (int i = 0; i < 3; i++) e->has_coll = e->has_coll || (ops[i] && ops[i]->has_coll);
        return;
    }
    if (e->kind == EX_CASE && e->agg_filter) { /* (the argument of an aggregate with FILTER) */
        e->coll = e->args[1]->coll, e->has_coll = e->args[1]->has_coll;
        return;
    }
    if (e->kind == EX_CAST || (e->kind == EX_UNARY && e->op == OP_POS)) {
        if (e->a) e->coll = e->a->coll, e->has_coll = e->a->has_coll;
        return;
    }
    if (e->kind == EX_SUBQUERY || e->kind == EX_EXISTS) return;
    for (int i = 0; i < 3; i++) {
        if (kids[i] && kids[i]->has_coll) {
            e->coll = kids[i]->coll, e->has_coll = true;
            return;
        }
    }
    for (int i = 0; i < e->nargs; i++) {
        if (e->args[i] && e->args[i]->has_coll) {
            e->coll = e->args[i]->coll, e->has_coll = true;
            return;
        }
    }
}

/* An operand of a row value comparison (rown set): an EX_ROW's values
 * bind one by one; anything else as usual. */
static bool bind_row_kid(Expr *k, const BindScope *sc, DbError *err) {
    if (!k || k->kind != EX_ROW) return bind_scoped(k, sc, err);
    for (int i = 0; i < k->nargs; i++) {
        if (!bind_scoped(k->args[i], sc, err)) return false;
    }
    k->konst = false;
    return true;
}

/* EX_ROWCMP, and IN, BETWEEN and CASE on row values. */
static bool bind_row_parent(Expr *e, const BindScope *sc, DbError *err) {
    if (!bind_row_kid(e->a, sc, err)) return false;
    if (e->kind == EX_CASE) {
        for (int i = 0; i < e->nargs; i++) {
            if (!(i % 2 == 0 && i + 1 < e->nargs ? bind_row_kid : bind_scoped)(e->args[i], sc, err)) return false;
        }
        if (!bind_scoped(e->b, sc, err)) return false;
    } else {
        if (!bind_row_kid(e->b, sc, err) || !bind_row_kid(e->c, sc, err)) return false;
        for (int i = 0; i < e->nargs; i++) {
            if (!bind_row_kid(e->args[i], sc, err)) return false;
        }
    }
    e->konst = false;
    return true;
}

bool bind_scoped(Expr *e, const BindScope *sc, DbError *err) {
    if (!e) return true;
    if (e->sub && sc->sel) sc->sel->subs = true;
    if (e->kind == EX_COLUMN) return bind_column(e, sc, err);
    if (e->kind == EX_LOOKUP) return true; /* (made from bound columns) */
    if (e->kind == EX_ROW) {
        db_error(err, "syntax_error", e->off, "row value misused");
        db_error_hint(err, "a row value (a, b) can be compared with another of the same size or a subquery, "
                           "tested with IN (SELECT …), or assigned with UPDATE … SET (a, b) = …");
        return false;
    }
    if (e->rown && e->kind != EX_SUBQUERY) return bind_row_parent(e, sc, err);
    if (e->kind == EX_STAR) return db_error(err, "syntax_error", e->off, "near \"*\": syntax error");
    if (e->kind == EX_LITERAL) {
        e->konst = true;
        return true;
    }
    if (e->kind == EX_FUNC && e->nagg_order && (e->win || aggregate_kind(e) == AGG_NONE)) {
        db_error(err, "syntax_error", e->agg_order[0].e->off, "ORDER BY may not be used with non-aggregate %s()",
                 e->name);
        db_error_hint(err, "expected ')', found ORDER: ORDER BY inside the parentheses works only for aggregates "
                           "such as group_concat(x ORDER BY y)");
        return false;
    }
    if (e->kind == EX_FUNC && e->win) return bind_window(e, sc, err);
    if (e->kind == EX_BINARY && e->op == OP_EQ && e->a && e->a->kind == EX_COLUMN &&
        fts_source(e->a, sc->sl, NULL) >= 0) {
        e->kind = EX_MATCH; /* t = 'query' is t MATCH 'query' */
    }
    if (e->kind == EX_MATCH) return bind_match(e, sc, err);
    if (e->kind == EX_FTS_AUX && e->fts_fn == FTS_FN_RANK) return bind_rank(e, sc); /* (a subquery's, which runs again) */
    if ((e->kind == EX_FUNC && !e->win && fts_function(e->name)) || e->kind == EX_FTS_AUX) {
        return bind_fts_func(e, sc, err);
    }
    AggKind akind = e->kind == EX_FUNC ? aggregate_kind(e) : AGG_NONE;
    bool scalar_func = e->kind == EX_FUNC && akind == AGG_NONE;
    if (scalar_func && !(e->fdef = check_function(e, err))) return false;
    if (e->fdef && e->fdef->nondet) { /* (its queries' results differ from run to run) */
        if (sc->sel) sc->sel->no_memo = true;
        outer_unsteady(sc->outer);
    }
    if (akind != AGG_NONE && !agg_check_args(e, akind, err)) return false;
    if (!bind_scoped(e->a, sc, err) || !bind_scoped(e->b, sc, err) || !bind_scoped(e->c, sc, err)) {
        return false;
    }
    bool konst = true;
    for (int i = 0; i < e->nargs; i++) {
        if (!bind_scoped(e->args[i], sc, err)) return false;
        konst = konst && e->args[i]->konst;
    }
    for (int i = 0; i < e->nagg_order; i++) {
        if (!bind_scoped(e->agg_order[i].e, sc, err)) return false;
    }
    if (akind != AGG_NONE && !agg_place(e, sc, err)) return false;
    /* Constant subtrees: literals, operators and casts over constants, and
     * calls of (all deterministic) scalar functions with constant
     * arguments, e.g. vector('[…]') or embed('text') in a search. */
    set_collation(e);
    switch (e->kind) {
    case EX_COLLATE:
    case EX_UNARY:
    case EX_CAST: e->konst = e->a && e->a->konst; break;
    case EX_BINARY: e->konst = e->a && e->a->konst && e->b && e->b->konst; break;
    case EX_FUNC: e->konst = scalar_func && konst && !e->star_arg && !(e->fdef && e->fdef->nondet); break;
    default: e->konst = false; break;
    }
    if (e->kind == EX_FUNC && e->konst && !e->cache) e->cache = &e->cache_store;
    return true;
}
