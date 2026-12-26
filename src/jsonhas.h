/* Whether a JSON list has a value, as a function of the row; the elements
 * of a document as json_each() gives them. */
#ifndef MINIDB_JSONHAS_H
#define MINIDB_JSONHAS_H

#include "ast.h"
#include "eval.h"
#include "jsonv.h"

struct FuncDef;

/* Queries that ask whether a value is in json_each(…) become calls of a
 * function of this module, in the tree of s (not in the subqueries of it
 * that stay); before it is bound. */
void json_has_turn(struct Select *s, Arena *a);
/* That function (Expr.fdef of its calls: it has no name for others). */
const struct FuncDef *json_has_def(void);

/* What of the elements is asked for, and where errors are reported. */
typedef struct EachHow {
    bool tree;       /* json_tree: all below, too */
    bool ids, paths; /* those values are read */
    uint32_t doc_off, path_off;
} EachHow;
/* Calls fn for each element of doc at the path; false: an error. */
bool json_elements(EvalCtx *ctx, Value doc, Value path, const EachHow *how, JvRowFn fn, void *ud);

#endif
