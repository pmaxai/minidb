#include "reader.h"
#include "lexer.h"
#include "neon.h"

#if defined(__SSE2__)
#include <emmintrin.h>
#endif
#include "util.h"

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <string.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

enum { S_NORMAL, S_SQUOTE, S_DQUOTE, S_BACKTICK, S_BRACKET, S_LINE_COMMENT, S_BLOCK_COMMENT };
enum { CHUNK = 65536, WIDE = 1 << 20 }; /* bytes a read asks for; after reader_widen */

void reader_init(StmtReader *r, int fd) {
    memset(r, 0, sizeof *r);
    r->fd = fd;
    sb_init(&r->buf);
    r->line = 1;
    r->col = 1;
    r->chunk = CHUNK;
}

void reader_widen(StmtReader *r) {
    if (r->chunk == WIDE) return;
    r->chunk = WIDE;
#ifdef F_SETPIPE_SZ
    struct stat st;
    if (fstat(r->fd, &st) != 0 || !S_ISFIFO(st.st_mode)) return;
    /* (refused where the user's pipes may not grow: then it stays) */
    if (fcntl(r->fd, F_SETPIPE_SZ, WIDE) < 0) (void)fcntl(r->fd, F_SETPIPE_SZ, WIDE / 4);
#endif
}

void reader_free(StmtReader *r) { sb_free(&r->buf); }

void text_position(const char *text, size_t off, int line, int col, int *out_line, int *out_col) {
    /* lines by memchr; the column counts the characters (UTF-8 lead
     * bytes) after the last newline, 8 bytes at a time */
    const char *p = text, *end = text + off;
    for (const char *nl; (nl = memchr(p, '\n', (size_t)(end - p))) != NULL; p = nl + 1) {
        line++;
        col = 1;
    }
    size_t cont = 0, n = (size_t)(end - p), i = 0;
    for (; i + 8 <= n; i += 8) {
        uint64_t w;
        memcpy(&w, p + i, 8);
        /* continuation bytes are 10xxxxxx: bit 7 set, bit 6 clear */
        cont += (size_t)__builtin_popcountll((w >> 7) & ~(w >> 6) & 0x0101010101010101ULL);
    }
    for (; i < n; i++) cont += ((unsigned char)p[i] & 0xC0) == 0x80;
    *out_line = line;
    *out_col = col + (int)(n - cont);
}

/* Skips the statement handed out last time (the bytes stay until the
 * next refill moves the rest to the front: moving them after every
 * statement cost O(buffer) per statement). */
static void drop_taken(StmtReader *r) {
    if (!r->taken) return;
    text_position(r->buf.buf + r->start, r->taken, r->line, r->col, &r->line, &r->col);
    r->start += r->taken;
    r->taken = 0;
}

static bool fill(StmtReader *r) {
    if (r->eof) return false;
    if (r->start) {
        memmove(r->buf.buf, r->buf.buf + r->start, r->buf.len - r->start);
        r->buf.len -= r->start;
        r->buf.buf[r->buf.len] = 0;
        r->scan -= r->start;
        r->from -= r->start;
        r->start = 0;
    }
    sb_reserve(&r->buf, r->chunk);
    if (r->idle) r->idle(r->idle_ud);
    for (;;) {
        ssize_t n = read(r->fd, r->buf.buf + r->buf.len, r->chunk);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            r->eof = true;
            return false;
        }
        r->buf.len += (size_t)n;
        r->buf.buf[r->buf.len] = 0;
        if (r->widen_full && (size_t)n == r->chunk) reader_widen(r);
        return true;
    }
}

/* Scans from r->scan; returns the index just past a statement-ending ';',
 * or 0 if more input is needed. */
/* Bytes that can change the lexical state from S_NORMAL (or end a
 * statement): everything else is skipped in a tight loop. */
static const unsigned char special[256] = {
    [';'] = 1, ['\''] = 1, ['"'] = 1, ['`'] = 1, ['['] = 1, ['-'] = 1, ['/'] = 1,
};

/* The closing byte of a quoted state (0 for comments). */
static char closer(int state) {
    switch (state) {
    case S_SQUOTE: return '\'';
    case S_DQUOTE: return '"';
    case S_BACKTICK: return '`';
    case S_BRACKET: return ']';
    case S_LINE_COMMENT: return '\n';
    default: return 0;
    }
}

/* The first byte from i that is special (or n): 16 bytes per step with
 * SSE2 (every x86-64 has it), then byte by byte. */
static size_t next_special(const char *s, size_t i, size_t n) {
#if defined(__SSE2__)
    const __m128i c1 = _mm_set1_epi8(';'), c2 = _mm_set1_epi8('\''), c3 = _mm_set1_epi8('"'),
                  c4 = _mm_set1_epi8('`'), c5 = _mm_set1_epi8('['), c6 = _mm_set1_epi8('-'), c7 = _mm_set1_epi8('/');
    for (; i + 16 <= n; i += 16) {
        __m128i v = _mm_loadu_si128((const __m128i *)(const void *)(s + i));
        __m128i m = _mm_or_si128(_mm_or_si128(_mm_or_si128(_mm_cmpeq_epi8(v, c1), _mm_cmpeq_epi8(v, c2)),
                                              _mm_or_si128(_mm_cmpeq_epi8(v, c3), _mm_cmpeq_epi8(v, c4))),
                                 _mm_or_si128(_mm_or_si128(_mm_cmpeq_epi8(v, c5), _mm_cmpeq_epi8(v, c6)),
                                              _mm_cmpeq_epi8(v, c7)));
        int mask = _mm_movemask_epi8(m);
        if (mask) return i + (size_t)__builtin_ctz((unsigned)mask);
    }
#elif defined(HAVE_NEON)
    i = neon_next_special(s, i, n);
#endif
    while (i < n && !special[(unsigned char)s[i]]) i++;
    return i;
}

/* Does the ';' after text[0 … n) end a statement of a trigger, not the
 * CREATE TRIGGER, which goes on until "; END;"? */
static bool inside_trigger(const char *text, size_t n) {
    size_t i = 0;
    while (i < n && (text[i] == ' ' || text[i] == '\n' || text[i] == '\r' || text[i] == '\t' || text[i] == '\f')) i++;
    if (i == n || (text[i] != 'c' && text[i] != 'C' && text[i] != '-' && text[i] != '/' && text[i] != ';' && text[i] != 'e' && text[i] != 'E' && text[i] != '\xEF')) return false;
    Lexer lx;
    lexer_init(&lx, text, n);
    Token t = lexer_next(&lx);
    while (tok_is_op(&t, ";")) t = lexer_next(&lx);
    if (tok_is_kw(&t, "EXPLAIN")) {
        t = lexer_next(&lx);
        if (tok_is_kw(&t, "QUERY")) t = lexer_next(&lx);
        if (tok_is_kw(&t, "PLAN")) t = lexer_next(&lx);
    }
    if (!tok_is_kw(&t, "CREATE")) return false;
    t = lexer_next(&lx);
    if (tok_is_kw(&t, "TEMP") || tok_is_kw(&t, "TEMPORARY")) t = lexer_next(&lx);
    if (!tok_is_kw(&t, "TRIGGER")) return false;
    bool semi = false, end = false, any = false; /* (the last token but one, the last) */
    for (t = lexer_next(&lx); t.kind != TK_EOF; t = lexer_next(&lx)) {
        end = semi && tok_is_kw(&t, "END");
        semi = tok_is_op(&t, ";");
        any |= tok_is_kw(&t, "BEGIN");
    }
    return any && !end; /* (without a BEGIN it is an error: no reason to swallow what follows) */
}

static size_t scan(StmtReader *r) {
    const char *s = r->buf.buf;
    size_t n = r->buf.len;
    while (r->scan < n) {
        size_t i = r->scan;
        if (r->state == S_NORMAL) {
            i = next_special(s, i, n);
            if (i == n) {
                r->scan = n;
                return 0;
            }
        } else if (r->state != S_BLOCK_COMMENT) {
            /* inside quotes or a line comment: jump to the closing byte */
            const char *e = memchr(s + i, closer(r->state), n - i);
            if (!e) {
                r->scan = n;
                return 0;
            }
            i = (size_t)(e - s);
        }
        r->scan = i;
        char c = s[i];
        bool has_next = i + 1 < n;
        char next = has_next ? s[i + 1] : 0;
        switch (r->state) {
        case S_NORMAL:
            if (c == ';') {
                r->scan = i + 1;
                if (inside_trigger(s + r->from, i - r->from)) continue;
                r->from = i + 1;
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

bool reader_more(StmtReader *r) {
    if (!r->ahead) r->ahead = scan(r);
    return r->ahead != 0;
}

/* Hands out buf[start, end). */
static bool hand_out(StmtReader *r, size_t end, const char **text, size_t *len, int *line, int *col) {
    r->taken = end - r->start;
    *text = r->buf.buf + r->start;
    *len = r->taken;
    *line = r->line;
    *col = r->col;
    return true;
}

/* What has arrived, without waiting (at most one read). */
static bool fill_ready(StmtReader *r) {
    struct pollfd p = {.fd = r->fd, .events = POLLIN};
    if (r->eof || r->ended) return false;
    int n = poll(&p, 1, 0);
    if (n < 0 && errno == EINTR) return false; /* (the caller looks again) */
    if (n == 0) return false;
    if (n < 0 || !(p.revents & POLLIN)) { /* closed, or not something to wait for */
        r->ended = true;
        return false;
    }
    void (*idle)(void *) = r->idle;
    r->idle = NULL;
    bool got = fill(r);
    r->idle = idle;
    /* (the end of the input is for reader_next to find, with what is left) */
    if (!got) r->eof = false, r->ended = true;
    return got;
}

bool reader_next_ready(StmtReader *r, const char **text, size_t *len, int *line, int *col) {
    drop_taken(r);
    size_t end = r->ahead ? r->ahead : scan(r);
    r->ahead = r->ahead2;
    r->ahead2 = 0;
    if (!end && fill_ready(r)) end = scan(r);
    return end && hand_out(r, end, text, len, line, col);
}

bool reader_peek(StmtReader *r, const char **text, size_t *len) {
    if (!reader_more(r)) return false;
    *text = r->buf.buf + r->start + r->taken;
    *len = r->ahead - r->start - r->taken;
    return true;
}

bool reader_peek2(StmtReader *r, const char **text, size_t *len) {
    if (!reader_more(r)) return false;
    if (!r->ahead2) r->ahead2 = scan(r);
    if (!r->ahead2) return false;
    *text = r->buf.buf + r->ahead;
    *len = r->ahead2 - r->ahead;
    return true;
}

bool reader_next(StmtReader *r, const char **text, size_t *len, int *line, int *col) {
    drop_taken(r);
    if (r->ahead) {
        size_t end = r->ahead;
        r->ahead = r->ahead2;
        r->ahead2 = 0;
        return hand_out(r, end, text, len, line, col);
    }
    for (;;) {
        size_t end = scan(r);
        if (end) {
            r->taken = end - r->start;
            break;
        }
        if (!fill(r)) {
            /* end of input: whatever is left is the last statement */
            if (r->scan < r->buf.len) continue; /* finish scanning with eof lookahead */
            if (r->buf.len == r->start) return false;
            r->taken = r->buf.len - r->start;
            break;
        }
    }
    *text = r->buf.buf + r->start;
    *len = r->taken;
    *line = r->line;
    *col = r->col;
    return true;
}

InputLeft input_left(int fd) {
    struct stat st;
    if (fstat(fd, &st) != 0) return INPUT_OPEN;
    if (S_ISREG(st.st_mode)) return lseek(fd, 0, SEEK_CUR) >= st.st_size ? INPUT_OVER : INPUT_COMING;
    int bytes = 0;
    struct pollfd p = {.fd = fd, .events = POLLIN};
    if (poll(&p, 1, 0) <= 0 || ioctl(fd, FIONREAD, &bytes) != 0) return INPUT_OPEN;
    if (bytes > 0) return INPUT_COMING;
    return S_ISFIFO(st.st_mode) && (p.revents & POLLHUP) ? INPUT_OVER : INPUT_OPEN;
}

InputLeft reader_left(const StmtReader *r) {
    for (size_t i = r->start + r->taken; i < r->buf.len; i++) {
        if (!strchr(" \t\r\n;", r->buf.buf[i])) return INPUT_COMING;
    }
    return r->eof ? INPUT_OVER : input_left(r->fd);
}
