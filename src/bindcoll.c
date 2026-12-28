/* Which collation a bound expression has, and which one a comparison uses
 * (eval.h). */
#include "exec_int.h"

/* A column's collation, seen through CAST and unary + (-1: none). */
static int column_coll(const Expr *e) {
    bool as_col = false;
    while (e && (e->kind == EX_CAST || (e->kind == EX_UNARY && e->op == OP_POS))) {
        as_col = as_col || e->as_col;
        e = e->a;
    }
    if (e && (e->kind == EX_COLUMN || e->of_row || (e->kind == EX_COLLATE && e->as_col))) return e->coll;
    return as_col || (e && e->as_col) ? COLL_BINARY : -1;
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
void bind_collation(Expr *e) {
    const Expr *kids[3] = {e->a, e->b, e->c};
    if (e->kind == EX_COLLATE) {
        e->has_coll = !e->as_col;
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
