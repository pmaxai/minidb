/* highlight() and snippet(): a row's text with the matches of its MATCH
 * marked. The same results as SQLite's functions of these names.
 *
 * Ownership: results live in the statement arena; the positions of the
 * matches and the output buffer are freed before returning. */
#include "fts_match_int.h"

#include <stdlib.h>
#include <string.h>

#include "strbuf.h"
#include "util.h"

/* Copies a text with its matches between open and close. Matches that
 * share tokens become one range (start..end). With last >= 0 only the
 * tokens first..last are copied; a range that begins before them or ends
 * after them is cut there. */
typedef struct Marker {
    const char *in;
    Value open, close;
    StrBuf out;
    long ipos;  /* the next token */
    long first, last;
    size_t off; /* the text up to here is done */
    bool is_open;
    const int64_t *inst; /* offset << 16 | phrase, sorted */
    size_t ninst, k;
    const int *psize;    /* tokens per phrase */
    long start, end;     /* current range, -1 = none */
} Marker;

static void next_range(Marker *p) {
    p->start = p->end = -1;
    for (; p->k < p->ninst; p->k++) {
        long io = (long)(p->inst[p->k] >> 16);
        long iend = io - 1 + p->psize[p->inst[p->k] & 0xffff];
        if (p->start < 0) {
            p->start = io;
            p->end = iend;
        } else if (io <= p->end) {
            if (iend > p->end) p->end = iend;
        } else {
            break;
        }
    }
}

static void put(StrBuf *out, Value v) {
    if (v.type != VT_NULL) sb_append(out, v.u.s, v.n);
}

static void copy_to(Marker *p, size_t end) {
    if (end > p->off) sb_append(&p->out, p->in + p->off, end - p->off);
    p->off = end;
}

static void mark(Marker *p, bool on) {
    if (p->is_open == on) return;
    put(&p->out, on ? p->open : p->close);
    p->is_open = on;
}

static int mark_token(void *ctx, const char *tok, size_t len, size_t s, size_t e) {
    (void)tok;
    (void)len;
    Marker *p = ctx;
    long ipos = p->ipos++;
    if (p->last >= 0) {
        if (ipos < p->first || ipos > p->last) return 0;
        if (p->first > 0 && ipos == p->first) p->off = s;
    }
    /* (trigram: a token that starts inside the range just copied does not
     * end the mark) */
    if (p->is_open && (ipos <= p->start || p->start < 0) && s > p->off) mark(p, false);
    if (ipos == p->start && !p->is_open) {
        copy_to(p, s);
        mark(p, true);
    }
    if (ipos == p->end) {
        mark(p, true); /* (it began before first) */
        copy_to(p, e);
        next_range(p);
    }
    if (ipos == p->last) {
        if (p->is_open && p->start >= 0 && ipos >= p->start) copy_to(p, e);
        mark(p, false);
        copy_to(p, e);
    }
    return 0;
}

/* The arguments after the table's name: the column, then n texts. */
static bool text_args(EvalCtx *ctx, const Expr *e, int n, int64_t *col, Value *texts) {
    Value v;
    if (!eval_expr(ctx, e->args[1], &v)) return false;
    *col = value_as_int(v);
    for (int i = 0; i < n; i++) {
        if (!eval_expr(ctx, e->args[i + 2], &texts[i])) return false;
        if (texts[i].type != VT_NULL && texts[i].type != VT_TEXT) texts[i] = value_to_text(ctx->arena, texts[i]);
    }
    return true;
}

static Value column_text(EvalCtx *ctx, const Expr *e, int col) {
    Value v = ctx->row[e->col + col];
    return v.type == VT_NULL || v.type == VT_TEXT || v.type == VT_BLOB ? v : value_to_text(ctx->arena, v);
}

static Value finish(EvalCtx *ctx, StrBuf *out) {
    Value v = value_copy(ctx->arena, v_text(out->buf ? out->buf : "", (uint32_t)out->len));
    sb_free(out);
    return v;
}

bool fts_highlight(EvalCtx *ctx, const Expr *e, FtsMatchCache *fc, Value *out) {
    int64_t col = 0;
    Value mk[2];
    if (!text_args(ctx, e, 2, &col, mk)) return false;
    const FtsTable *ft = e->fts_table->fts;
    if (col < 0 || col >= ft->ncols) {
        *out = v_text("", 0);
        return true;
    }
    Value v = column_text(ctx, e, (int)col);
    if (v.type == VT_NULL) {
        *out = v;
        return true;
    }
    PosList inst = {0};
    Marker p = {.in = v.u.s, .open = mk[0], .close = mk[1], .last = -1};
    if (fc && fc->q) {
        fts_instances(fc, fts_tokenize_row(ctx, fc, ctx->row + e->col), (int)col, &inst);
        int np;
        p.psize = fts_phrase_sizes(ctx, fc, &np);
    }
    p.inst = inst.p;
    p.ninst = inst.n;
    sb_init(&p.out);
    next_range(&p);
    fts_tokenize(ft->tok, v.u.s, v.n, &p, mark_token);
    mark(&p, false);
    copy_to(&p, v.n);
    *out = finish(ctx, &p.out);
    free(inst.p);
    return true;
}

/* ---- snippet(t, column (-1: any), open, close, ellipsis, tokens) ---- */

/* The tokens a sentence starts with: the first one, and those after '.'
 * or ':' and white space. */
typedef struct Sentences {
    const char *in;
    long ntok;
    VEC(long) starts;
} Sentences;

static int sentence_token(void *ctx, const char *tok, size_t len, size_t s, size_t e) {
    (void)tok;
    (void)len;
    (void)e;
    Sentences *p = ctx;
    size_t i = s;
    while (i > 0 && (p->in[i - 1] == ' ' || p->in[i - 1] == '\t' || p->in[i - 1] == '\n' || p->in[i - 1] == '\r')) i--;
    if (p->ntok == 0 || (i < s && i > 0 && (p->in[i - 1] == '.' || p->in[i - 1] == ':'))) vec_push(&p->starts, p->ntok);
    p->ntok++;
    return 0;
}

/* What the tokens from..from + n - 1 show: 1000 for every phrase, 1 for
 * each further occurrence. *centre: where to start instead so that these
 * matches are in the middle. */
static int window_score(const PosList *inst, const int *psize, bool *seen, int nphr, long from, long n, long ncol,
                        long *centre) {
    int score = 0;
    long first = -1, last = 0;
    memset(seen, 0, sizeof *seen * (size_t)nphr);
    for (size_t i = 0; i < inst->n; i++) {
        long io = (long)(inst->p[i] >> 16);
        int ph = (int)(inst->p[i] & 0xffff);
        if (io < from || io >= from + n) continue;
        score += seen[ph] ? 1 : 1000;
        seen[ph] = true;
        if (first < 0) first = io;
        last = io + psize[ph];
    }
    if (centre) {
        long c = first - (n - (last - first)) / 2;
        if (c + n > ncol) c = ncol - n;
        *centre = c < 0 ? 0 : c;
    }
    return score;
}

typedef struct Window {
    int score, col;
    long start, ncol; /* ncol: tokens of the column */
} Window;

static void take_better(Window *best, int score, int col, long start, long ncol) {
    if (score > best->score) *best = (Window){score, col, start, ncol};
}

/* The best n tokens of column col: around each match, and from the start
 * of the sentence it is in (a little better, best at the text's start). */
static void column_windows(const PosList *inst, const int *psize, bool *seen, int nphr, const Sentences *s, int col,
                           long n, Window *best) {
    for (size_t i = 0; i < inst->n; i++) {
        long io = (long)(inst->p[i] >> 16), centre;
        int score = window_score(inst, psize, seen, nphr, io, n, s->ntok, &centre);
        take_better(best, score, col, centre, s->ntok);
        if (s->starts.len == 0 || s->ntok <= n) continue;
        size_t j = 0;
        while (j + 1 < s->starts.len && s->starts.items[j + 1] <= io) j++;
        long from = s->starts.items[j];
        if (from >= io) continue;
        score = window_score(inst, psize, seen, nphr, from, n, s->ntok, NULL);
        take_better(best, score + (from == 0 ? 120 : 100), col, from, s->ntok);
    }
}

bool fts_snippet(EvalCtx *ctx, const Expr *e, FtsMatchCache *fc, Value *out) {
    int64_t want;
    Value mk[3], vn;
    if (!text_args(ctx, e, 3, &want, mk) || !eval_expr(ctx, e->args[5], &vn)) return false;
    const FtsTable *ft = e->fts_table->fts;
    if (want >= ft->ncols) {
        db_error(ctx->err, "syntax_error", e->off, "column index out of range");
        db_error_hint(ctx->err, "expected a column number from 0 to %d, or -1 for any column, found %lld", ft->ncols - 1,
                      (long long)want);
        return false;
    }
    int64_t n64 = value_as_int(vn);
    long n = n64 < 1 ? 1 : n64 > INT32_MAX ? INT32_MAX : (long)n64;
    bool query = fc && fc->q;
    int nphr = 0;
    int *psize = query ? fts_phrase_sizes(ctx, fc, &nphr) : NULL;
    bool *seen = arena_alloc(ctx->arena, (size_t)nphr + 1);
    const ColToks *cols = query ? fts_tokenize_row(ctx, fc, ctx->row + e->col) : NULL;
    Window best = {0, want > 0 ? (int)want : 0, 0, 0};
    PosList *inst = xcalloc((size_t)ft->ncols, sizeof *inst);
    for (int c = 0; c < ft->ncols; c++) {
        if (ft->unindexed[c] || (want >= 0 && c != want)) continue;
        Value v = column_text(ctx, e, c);
        if (v.type == VT_NULL) continue;
        Sentences s = {.in = v.u.s};
        fts_tokenize(ft->tok, v.u.s, v.n, &s, sentence_token);
        if (query) fts_instances(fc, cols, c, &inst[c]);
        column_windows(&inst[c], psize, seen, nphr, &s, c, n, &best);
        if (best.score == 0 && c == best.col) best.ncol = s.ntok;
        vec_free(&s.starts);
    }
    Value v = column_text(ctx, e, best.col);
    if (v.type == VT_NULL) {
        *out = v;
    } else {
        Marker p = {.in = v.u.s, .open = mk[0], .close = mk[1], .psize = psize, .first = best.start};
        p.last = best.start + n - 1;
        p.inst = inst[best.col].p;
        p.ninst = inst[best.col].n;
        sb_init(&p.out);
        if (best.start > 0) put(&p.out, mk[2]);
        next_range(&p);
        while (p.start >= 0 && p.start < best.start) next_range(&p);
        fts_tokenize(ft->tok, v.u.s, v.n, &p, mark_token);
        mark(&p, false);
        if (p.last >= best.ncol - 1) copy_to(&p, v.n);
        else put(&p.out, mk[2]);
        *out = finish(ctx, &p.out);
    }
    for (int c = 0; c < ft->ncols; c++) free(inst[c].p);
    free(inst);
    return true;
}
