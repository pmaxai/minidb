#include "output.h"

#include <string.h>
#include <time.h>

void out_init(Output *o, FILE *fp, bool json) {
    memset(o, 0, sizeof *o);
    o->fp = fp;
    o->json = json;
    sb_init(&o->line);
}

void out_init_buf(Output *o, StrBuf *sink) {
    out_init(o, NULL, true);
    o->sink = sink;
}

void out_free(Output *o) { sb_free(&o->line); }

void out_discard(Output *o) {
    sb_clear(&o->line);
    o->pending = false;
    o->ncols = 0;
    o->nrows = 0;
}

/* The finished line waits in the buffer until out_flush, so the executor
 * can commit before the line is printed (durability, SPEC stage 6). */
static void flush_line(Output *o) {
    sb_putc(&o->line, '\n');
    o->pending = true;
}

/* Lines wait at most about HOLD_US and one statement, and only after
 * STREAK statements that took QUICK_US or less. */
enum { STREAK = 8, QUICK_US = 100, HOLD_US = 300 };

static int64_t now_us(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000000 + t.tv_nsec / 1000;
}

void out_next(Output *o, bool more) {
    const int64_t now = now_us();
    o->quick = o->start && now - o->start <= QUICK_US ? o->quick + (o->quick < STREAK) : 0;
    o->start = now;
    o->more = more;
}

void out_flush(Output *o) {
    if (!o->pending || (!o->fp && !o->sink)) return; /* (a scratch Output keeps its line for out_take) */
    if (o->sink) {
        sb_append(o->sink, o->line.buf, o->line.len);
    } else {
        fwrite(o->line.buf, 1, o->line.len, o->fp);
        const bool was = o->held;
        const int64_t now = o->more && o->quick >= STREAK ? now_us() : 0;
        o->streak = o->lazy && now && now - o->start <= QUICK_US && (!was || now - o->since <= HOLD_US);
        o->held = (o->lazy && o->brief) || o->streak;
        if (!o->held) fflush(o->fp);
        else if (!was) o->since = now;
    }
    sb_clear(&o->line);
    o->pending = o->brief = false;
}

void out_lines(Output *o, const char *lines, size_t n) {
    fwrite(lines, 1, n, o->fp);
    o->held = false;
    fflush(o->fp);
}

void out_sync(Output *o) {
    if (o->held) fflush(o->fp);
    o->held = o->streak = false;
}

void out_ok(Output *o) {
    sb_clear(&o->line);
    sb_puts(&o->line, o->json ? "{\"ok\": true}" : "OK");
    o->failed = false;
    o->changes = 0;
    flush_line(o);
}

void out_take(Output *dst, Output *src) {
    sb_clear(&dst->line);
    sb_append(&dst->line, src->line.buf, src->line.len);
    dst->pending = src->pending;
    dst->failed = src->failed;
    dst->changes = src->changes;
    sb_clear(&src->line);
    src->pending = false;
}

void out_begin_rows(Output *o, int ncols, const char *const *names) {
    sb_clear(&o->line);
    o->failed = false;
    o->ncols = ncols;
    o->nrows = 0;
    if (o->json) {
        sb_puts(&o->line, "{\"ok\": true, \"columns\": [");
        for (int i = 0; i < ncols; i++) {
            if (i) sb_puts(&o->line, ", ");
            sb_json_string(&o->line, names[i], strlen(names[i]));
        }
        sb_puts(&o->line, "], \"rows\": [");
    } else {
        for (int i = 0; i < ncols; i++) {
            if (i) sb_puts(&o->line, " | ");
            sb_puts(&o->line, names[i]);
        }
    }
}

void out_row(Output *o, const Value *vals) {
    if (o->json) {
        if (o->nrows) sb_puts(&o->line, ", ");
        sb_putc(&o->line, '[');
        for (int i = 0; i < o->ncols; i++) {
            if (i) sb_puts(&o->line, ", ");
            value_to_json(&o->line, vals[i]);
        }
        sb_putc(&o->line, ']');
    } else {
        sb_putc(&o->line, '\n');
        for (int i = 0; i < o->ncols; i++) {
            if (i) sb_puts(&o->line, " | ");
            Value v = vals[i];
            if (v.type == VT_NULL) sb_puts(&o->line, "NULL");
            else if (v.type == VT_TEXT) sb_append(&o->line, v.u.s, v.n);
            else value_to_json(&o->line, v);
        }
    }
    o->nrows++;
}

void out_end_rows(Output *o) {
    if (o->json) sb_puts(&o->line, "]}");
    flush_line(o);
}

void out_changes(Output *o, long long changes) {
    sb_clear(&o->line);
    o->failed = false;
    o->changes = changes;
    if (o->json) {
        sb_puts(&o->line, "{\"ok\": true, \"changes\": ");
        sb_put_i64(&o->line, changes);
        sb_putc(&o->line, '}');
    }
    else sb_printf(&o->line, "OK (%lld changes)", changes);
    flush_line(o);
}

void out_error(Output *o, const DbError *e, int line, int col) {
    sb_clear(&o->line);
    o->failed = true;
    const char *code = e->code ? e->code : "internal_error";
    o->code = code;
    if (o->json) {
        sb_puts(&o->line, "{\"ok\": false, \"error\": {\"code\": ");
        sb_json_string(&o->line, code, strlen(code));
        sb_puts(&o->line, ", \"message\": ");
        sb_json_string(&o->line, e->message, strlen(e->message));
        sb_printf(&o->line, ", \"line\": %d, \"column\": %d, \"hint\": ", line, col);
        sb_json_string(&o->line, e->hint, strlen(e->hint));
        sb_puts(&o->line, "}}");
    } else {
        sb_printf(&o->line, "Error (%s) at line %d, column %d: %s", code, line, col, e->message);
        if (e->hint[0]) sb_printf(&o->line, "\n  hint: %s", e->hint);
    }
    flush_line(o);
}
