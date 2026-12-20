/* PRAGMA statements and the settings of the run (pragma.h). */
#include "pragma.h"

#include "exec_int.h"
#include "util.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static double recall_target = -1; /* < 0: not read from the environment yet */

/* A recall target from a number or a text ('exact', '0.9'); false if it
 * is none (outside [0.5, 1], NULL, other text). */
static bool recall_from_value(Value v, double *r) {
    double x;
    if (v.type == VT_INT) {
        x = (double)v.u.i;
    } else if (v.type == VT_REAL) {
        x = v.u.r;
    } else if (v.type == VT_TEXT) {
        char buf[64];
        size_t n = v.n < sizeof buf - 1 ? v.n : sizeof buf - 1;
        memcpy(buf, v.u.s, n);
        buf[n] = 0;
        if (ascii_casecmp_n(buf, n, "exact", 5) == 0) {
            *r = 1;
            return true;
        }
        char *end;
        x = strtod(buf, &end);
        while (*end == ' ') end++;
        if (end == buf || *end || n != v.n) return false;
    } else {
        return false;
    }
    if (!(x >= 0.5 && x <= 1.0)) return false;
    *r = x;
    return true;
}

double vector_recall(void) {
    if (recall_target < 0) {
        recall_target = 0.95;
        const char *env = getenv("MINIDB_VECTOR_RECALL");
        if (env && *env) {
            double r;
            if (recall_from_value(v_text(env, (uint32_t)strlen(env)), &r)) {
                recall_target = r;
            } else {
                fprintf(stderr, "minidb: MINIDB_VECTOR_RECALL=%s is not a recall target between 0.5 and 1 or "
                                "'exact'; using 0.95\n", env);
            }
        }
    }
    return recall_target;
}

void vector_recall_set(double r) {
    recall_target = r;
}

const char *vector_recall_text(char *buf, int len) {
    double r = vector_recall();
    if (r >= 1) snprintf(buf, (size_t)len, "1 (exact)");
    else snprintf(buf, (size_t)len, "%.15g", r);
    return buf;
}

bool exec_pragma(Db *db, const PragmaStmt *pr, Output *out, DbError *err) {
    size_t nl = strlen(pr->name);
    if (ascii_casecmp_n(pr->name, nl, "vector_recall", 13) != 0) {
        out_changes(out, 0); /* as SQLite: an unknown pragma does nothing */
        return true;
    }
    if (!pr->has_value) {
        static const char *const names[] = {"vector_recall"};
        out_begin_rows(out, 1, names);
        double r = vector_recall();
        Value v = r >= 1 ? v_int(1) : v_real(r);
        out_row(out, &v);
        out_end_rows(out);
        return true;
    }
    Value v;
    if (pr->is_name) {
        v = v_text(pr->name_value, (uint32_t)strlen(pr->name_value));
    } else {
        EvalCtx ctx = {.arena = &db->stmt_arena, .err = err};
        if (!bind_expr(pr->value, NULL, err) || !eval_expr(&ctx, pr->value, &v)) return false;
    }
    double r;
    if (!recall_from_value(v, &r)) {
        db_error(err, "syntax_error", pr->value_off, "invalid value for PRAGMA vector_recall");
        db_error_hint(err, "expected a recall target between 0.5 and 1 or 'exact' (1 = exact search)");
        return false;
    }
    vector_recall_set(r);
    out_changes(out, 0);
    return true;
}
