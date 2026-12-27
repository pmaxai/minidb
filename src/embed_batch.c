/* The texts of embed() calls gathered from several rows (EmbedBatch:
 * exec_int.h), so that a model turns many into vectors at once. The texts lie
 * in the caller's arena, the lists on the heap. */
#include "embed.h"
#include "exec_int.h"

#include <string.h>
#include <strings.h>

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
