/* LIMIT for a subquery: see push.c and push_int.h. */
#include "aggregate.h"
#include "push_int.h"

#include <string.h>

static bool same(const char *a, const char *b) { return ascii_casecmp_n(a, strlen(a), b, strlen(b)) == 0; }

static bool number(const Expr *e, int64_t *n) {
    if (e->kind != EX_LITERAL || e->lit.type != VT_INT || e->lit.u.i < 0) return false;
    *n = e->lit.u.i;
    return true;
}

static Expr *literal(Arena *a, int64_t n, const Expr *at) {
    Expr *e = arena_alloc(a, sizeof *e);
    e->kind = EX_LITERAL;
    e->lit = v_int(n);
    e->off = at->off;
    e->end = at->end;
    return e;
}

/* Do the arms of a UNION ALL sort by the column that e names as what reads it
 * does: all in one collation? */
static bool sorts_alike(const Push *p, const Expr *e) {
    const int at = push_place_of(p, e->name);
    int coll = -1;
    for (const Select *c = p->head; c && at >= 0; c = c->next) {
        const Expr *x = query_col(p->db, p->a, c, p->sees, at);
        if (!x || x->kind == EX_SUBQUERY) return false;
        const int own = push_result_coll(p, c, at);
        if (own < 0 || (coll >= 0 && own != coll)) return false;
        coll = own;
    }
    return coll >= 0 && !p->sets;
}

void push_limit(Push *p, bool ordered) {
    const Select *s = p->by;
    Select *q = p->sub;
    int64_t n, skip = 0;
    if (s->nfrom != 1 || !s->limit || s->compound || s->values || s->distinct || s->ngroup || s->having || !s->norder != !ordered ||
        q->limit || q->offset || q->values) {
        return;
    }
    if (!number(s->limit, &n) || (s->offset && !number(s->offset, &skip)) || n > INT64_MAX - skip) return;
    for (int i = 0; i < s->ncols; i++) {
        if (agg_find(s->cols[i].e) || has_window(s->cols[i].e)) return;
    }
    OrderTerm *by = ordered ? arena_alloc(p->a, sizeof *by * (size_t)s->norder) : NULL;
    for (int i = 0; ordered && i < s->norder; i++) {
        const Expr *e = s->order[i].e;
        bool plain;
        if (e->kind != EX_COLUMN || e->star || (e->table && !same(item_called(p->it), e->table)) || !((push_kept_alike(p, e, &plain) && plain) || sorts_alike(p, e))) return;
        for (int c = 0; c < s->ncols; c++) { /* (a result column's name comes before the subquery's) */
            if (s->cols[c].alias && !e->table && same(s->cols[c].alias, e->name)) return;
        }
        by[i] = s->order[i];
        by[i].e = literal(p->a, push_place_of(p, e->name) + 1, e);
    }
    if (ordered) q->order = by, q->norder = s->norder;
    q->limit = literal(p->a, n + skip, s->limit);
    q->limit->bound = true; /* (SQLite's plan knows nothing of it) */
}

/* Does t say no more than that rn is at most rn_most? */
static bool only_rn(const Push *p, const Expr *t) {
    const Expr *c = t->kind == EX_BINARY && (t->op == OP_EQ || t->op == OP_LE || t->op == OP_LT) ? t->a : NULL;
    if (!c || c->kind != EX_COLUMN || c->star || (c->table && !same(item_called(p->it), c->table)) || push_result_column(p, c->name) != p->sub->rn) return false;
    return t->op != OP_EQ || p->sub->rn_most == 1;
}

/* min() or max() of a distance: the groups that lead by it can be searched for. */
static bool best_distance(const Push *p, const Expr *e) {
    const Expr *agg = agg_find(e);
    if (!agg || agg->nargs != 1) return false;
    const AggKind kind = aggregate_kind(agg);
    return (kind == AGG_MIN || kind == AGG_MAX) && item_names_distance(p->db, p->a, p->sub, p->sees, agg->args[0]);
}

static bool only_groups(const Select *q) {
    for (int i = 0; i < q->ncols; i++) {
        if (q->cols[i].e->kind == EX_STAR || has_window(q->cols[i].e)) return false;
    }
    return q->ngroup && !q->compound && !q->values && !q->distinct && !q->norder && !q->limit && !q->offset;
}

/* SELECT … FROM (… row_number() OVER (PARTITION BY doc ORDER BY d) AS rn …)
 * WHERE rn = 1 ORDER BY d LIMIT 10: the subquery hears of the rest, too. With
 * other conditions or a join it cannot know how many are enough (guess.h). The
 * same for SELECT … FROM (SELECT doc, min(distance) AS d … GROUP BY doc) ORDER
 * BY d LIMIT 10. */
void push_lead(Push *p) {
    Select *s = p->by;
    Select *q = p->sub;
    int64_t n, skip = 0;
    const bool groups = !q->rn_most && only_groups(q) && !p->db->plan;
    if ((!q->rn_most && !groups) || q->lead || !s->limit || !s->norder || s->compound || s->distinct || s->ngroup || s->having) return;
    const bool alone = s->nfrom == 1 && (groups ? (!s->where || p->sure) && s->norder == 1 : s->where && only_rn(p, s->where));
    if (!alone && (!p->top || s->guess || s->guessed || p->it->join == JOIN_LEFT || p->it < s->from || p->it >= s->from + s->nfrom)) return;
    for (int k = 0; k < s->nfrom && !alone; k++) {
        if (s->from[k].join == JOIN_RIGHT || s->from[k].join == JOIN_FULL || s->from[k].natural || s->from[k].nusing) return;
    }
    if (!number(s->limit, &n) || (s->offset && !number(s->offset, &skip)) || n > 10000 || skip > 10000 || (!alone && n + skip > 1000)) return;
    for (int i = 0; i < s->ncols; i++) {
        if (agg_find(s->cols[i].e) || has_window(s->cols[i].e)) return;
    }
    const Expr *e = s->order[0].e;
    int64_t at = 0;
    if (term_number(e, &at)) {
        for (int i = 0; i < s->ncols; i++) {
            if (s->cols[i].e->kind == EX_STAR) return;
        }
        if (at < 1 || at > s->ncols) return;
        e = s->cols[at - 1].e;
    }
    for (int i = 0; i < s->ncols && !at && e->kind == EX_COLUMN && !e->table; i++) { /* (a result's name comes before the subquery's) */
        if (!s->cols[i].alias || !same(s->cols[i].alias, e->name)) continue;
        e = s->cols[i].e;
        break;
    }
    const int col = e->kind == EX_COLUMN && !e->star ? push_place_of(p, e->name) : -1;
    if (col < 0 || p->shown.more || (e->table && !same(item_called(p->it), e->table))) return;
    for (int k = 0; k < s->nfrom && !e->table; k++) { /* (no other table's) */
        if (&s->from[k] != p->it && push_item_has(p, s, k, e->name)) return;
    }
    const int64_t most = alone ? n + skip : 2 * (n + skip) + 8;
    if (groups) {
        if (col >= q->ncols || !best_distance(p, q->cols[col].e) || !query_reads_large(p->db, p->a, q, p->sees)) return;
        q->order = arena_alloc(p->a, sizeof *q->order);
        q->order[0] = s->order[0];
        q->order[0].e = literal(p->a, col + 1, s->limit);
        q->norder = 1;
        q->limit = literal(p->a, most, s->limit);
        q->limit->bound = true;
        q->no_ties = !alone; /* (which of equal ones come first is this query's matter) */
    }
    q->lead = arena_alloc(p->a, sizeof *q->lead);
    *q->lead = s->order[0];
    q->lead->e = NULL; /* (once it is bound) */
    q->lead_col = col + 1;
    q->rn_cut = arena_alloc(p->a, sizeof *q->rn_cut);
    if (!groups) q->rn_lead = most;
    if (alone) return;
    s->guess = q;
    s->guess_item = (int)(p->it - s->from);
}
