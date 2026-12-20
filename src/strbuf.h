/* String builder: a growable, always NUL-terminated byte buffer.
 *
 * Ownership: the StrBuf owns buf (heap); sb_free() releases it.
 * sb_take() hands the buffer to the caller, who must free() it. */
#ifndef MINIDB_STRBUF_H
#define MINIDB_STRBUF_H

#include <stddef.h>
#include <stdint.h>

typedef struct StrBuf {
    char *buf;
    size_t len;
    size_t cap;
} StrBuf;

void sb_init(StrBuf *sb);
void sb_free(StrBuf *sb);
void sb_clear(StrBuf *sb);
void sb_reserve(StrBuf *sb, size_t extra);
void sb_append(StrBuf *sb, const char *s, size_t n);
void sb_puts(StrBuf *sb, const char *s);
void sb_putc(StrBuf *sb, char c);
/* v in decimal (as "%lld", without printf). */
void sb_put_i64(StrBuf *sb, int64_t v);
/* v in decimal into buf (at least 21 bytes, not terminated); its length. */
size_t fmt_i64(char *buf, int64_t v);
void sb_printf(StrBuf *sb, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));
/* Append s as a JSON string literal, with quotes and escapes. */
void sb_json_string(StrBuf *sb, const char *s, size_t n);
char *sb_take(StrBuf *sb);
/* Returns a NUL-terminated view (valid until the next change). */
static inline const char *sb_cstr(StrBuf *sb) { return sb->buf ? sb->buf : ""; }

#endif
