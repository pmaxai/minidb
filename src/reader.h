/* Statement reader: reads SQL from a file descriptor and hands out one
 * complete statement at a time, as soon as its ';' has arrived. A ';'
 * inside a string, quoted name or comment does not end a statement, nor one
 * inside CREATE TRIGGER … BEGIN …; END;
 *
 * Ownership: the reader owns its buffer; the text returned by
 * reader_next() stays valid until the next call. */
#ifndef MINIDB_READER_H
#define MINIDB_READER_H

#include <stdbool.h>
#include <stddef.h>

#include "strbuf.h"

typedef struct StmtReader {
    int fd;
    StrBuf buf;
    size_t start;       /* buf[start..] is not handed out yet (compacted on refill) */
    size_t scan;        /* bytes of buf already scanned */
    size_t from;        /* where the statement being scanned starts */
    size_t taken;       /* bytes handed out by the previous call, from start */
    int state;          /* lexical state at `scan` */
    bool eof;
    int line, col;      /* position of buf[start] in the whole input (1-based) */
    void (*idle)(void *); /* called before waiting for more input (NULL: nothing) */
    void *idle_ud;
    size_t ahead;       /* end of the statement after the one handed out, if
                           reader_more found it (0: not looked for) */
    size_t ahead2;      /* end of the one after that (reader_peek2), else 0 */
    bool ended;         /* reader_next_ready saw the end of the input */
    size_t chunk;       /* bytes asked for in one read */
    bool widen_full;    /* reader_widen as soon as a read comes back full (the
                           client sends faster than its pipe lets it: method
                           batched of area statements, pipeline.h) */
} StmtReader;

void reader_init(StmtReader *r, int fd);
void reader_free(StmtReader *r);
/* Returns false at end of input. line and col give the position of text[0]. */
bool reader_next(StmtReader *r, const char **text, size_t *len, int *line, int *col);
/* For a load of long statements (ahead.h): reads of 1 MB, and a pipe that
 * holds as much where the system has one to offer (Linux), so that the
 * statement after the one that runs is in memory whole more often than
 * with 64 KB of each. Once; nothing changes if the pipe stays as it is. */
void reader_widen(StmtReader *r);
/* While a statement runs: is the next one in memory already, complete?
 * Reads nothing; the text handed out stays valid. */
bool reader_more(StmtReader *r);
/* … and its text. */
bool reader_peek(StmtReader *r, const char **text, size_t *len);
/* The statement after that one, on the same terms. */
bool reader_peek2(StmtReader *r, const char **text, size_t *len);
/* reader_next that never waits: false when no complete statement is in
 * memory and none has arrived (the caller then waits with reader_next;
 * the end of the input is found there too). Does not call idle. */
bool reader_next_ready(StmtReader *r, const char **text, size_t *len, int *line, int *col);
/* After reader_next_ready returned false: nothing more will arrive (what
 * is left, if anything, is reader_next's last statement). */
static inline bool reader_ended(const StmtReader *r) { return r->ended; }
/* What is known, while a statement runs, of those after it: there are none
 * (a script from a file or a closed pipe that ends with it), there are some
 * (the first bytes of one are here already), or neither. */
typedef enum InputLeft { INPUT_OPEN, INPUT_OVER, INPUT_COMING } InputLeft;
InputLeft reader_left(const StmtReader *r);
/* The same for input read from fd of which nothing waits in memory. */
InputLeft input_left(int fd);
static inline bool reader_over(const StmtReader *r) { return reader_left(r) == INPUT_OVER; }

/* Line and column (1-based, column counted in characters) of byte `off`
 * of text that starts at (line, col). */
void text_position(const char *text, size_t off, int line, int col, int *out_line, int *out_col);

#endif
