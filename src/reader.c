#include "reader.h"
#include "util.h"

#include <errno.h>
#include <string.h>
#include <unistd.h>

enum { S_NORMAL, S_SQUOTE, S_DQUOTE, S_BACKTICK, S_BRACKET, S_LINE_COMMENT, S_BLOCK_COMMENT };

void reader_init(StmtReader *r, int fd) {
    memset(r, 0, sizeof *r);
    r->fd = fd;
    sb_init(&r->buf);
    r->line = 1;
    r->col = 1;
}

void reader_free(StmtReader *r) { sb_free(&r->buf); }

void text_position(const char *text, size_t off, int line, int col, int *out_line, int *out_col) {
    for (size_t i = 0; i < off; i++) {
        unsigned char c = (unsigned char)text[i];
        if (c == '\n') {
            line++;
            col = 1;
        } else if ((c & 0xC0) != 0x80) {
            col++;
        }
    }
    *out_line = line;
    *out_col = col;
}

/* Drops the statement handed out last time from the buffer. */
static void drop_taken(StmtReader *r) {
    if (!r->taken) return;
    text_position(r->buf.buf, r->taken, r->line, r->col, &r->line, &r->col);
    memmove(r->buf.buf, r->buf.buf + r->taken, r->buf.len - r->taken);
    r->buf.len -= r->taken;
    r->buf.buf[r->buf.len] = 0;
    r->scan -= r->taken;
    r->taken = 0;
}

static bool fill(StmtReader *r) {
    if (r->eof) return false;
    sb_reserve(&r->buf, 65536);
    for (;;) {
        ssize_t n = read(r->fd, r->buf.buf + r->buf.len, 65536);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            r->eof = true;
            return false;
        }
        r->buf.len += (size_t)n;
        r->buf.buf[r->buf.len] = 0;
        return true;
    }
}

/* Scans from r->scan; returns the index just past a statement-ending ';',
 * or 0 if more input is needed. */
static size_t scan(StmtReader *r) {
    const char *s = r->buf.buf;
    size_t n = r->buf.len;
    while (r->scan < n) {
        size_t i = r->scan;
        char c = s[i];
        bool has_next = i + 1 < n;
        char next = has_next ? s[i + 1] : 0;
        switch (r->state) {
        case S_NORMAL:
            if (c == ';') {
                r->scan = i + 1;
                return i + 1;
            }
            if (c == '\'') r->state = S_SQUOTE;
            else if (c == '"') r->state = S_DQUOTE;
            else if (c == '`') r->state = S_BACKTICK;
            else if (c == '[') r->state = S_BRACKET;
            else if (c == '-' || c == '/') {
                if (!has_next && !r->eof) return 0; /* need lookahead */
                if (c == '-' && next == '-') {
                    r->state = S_LINE_COMMENT;
                    r->scan = i + 2;
                    continue;
                }
                if (c == '/' && next == '*') {
                    r->state = S_BLOCK_COMMENT;
                    r->scan = i + 2;
                    continue;
                }
            }
            break;
        case S_SQUOTE: if (c == '\'') r->state = S_NORMAL; break;
        case S_DQUOTE: if (c == '"') r->state = S_NORMAL; break;
        case S_BACKTICK: if (c == '`') r->state = S_NORMAL; break;
        case S_BRACKET: if (c == ']') r->state = S_NORMAL; break;
        case S_LINE_COMMENT: if (c == '\n') r->state = S_NORMAL; break;
        case S_BLOCK_COMMENT:
            if (c == '*') {
                if (!has_next && !r->eof) return 0;
                if (next == '/') {
                    r->state = S_NORMAL;
                    r->scan = i + 2;
                    continue;
                }
            }
            break;
        }
        r->scan = i + 1;
    }
    return 0;
}

bool reader_next(StmtReader *r, const char **text, size_t *len, int *line, int *col) {
    drop_taken(r);
    for (;;) {
        size_t end = scan(r);
        if (end) {
            r->taken = end;
            break;
        }
        if (!fill(r)) {
            /* end of input: whatever is left is the last statement */
            if (r->scan < r->buf.len) continue; /* finish scanning with eof lookahead */
            if (r->buf.len == 0) return false;
            r->taken = r->buf.len;
            break;
        }
    }
    *text = r->buf.buf;
    *len = r->taken;
    *line = r->line;
    *col = r->col;
    return true;
}
