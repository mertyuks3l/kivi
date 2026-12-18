/* buf.h - growable byte buffer with a read cursor.
 *
 * Used for per-client query/reply buffers and the AOF buffer. Data lives in
 * data[pos, len); consuming bytes only advances pos, and the buffer is
 * compacted lazily when it needs to grow. */
#ifndef KIVI_BUF_H
#define KIVI_BUF_H

#include <stddef.h>

typedef struct {
    char *data;
    size_t len; /* bytes written */
    size_t cap; /* bytes allocated */
    size_t pos; /* read cursor */
} buf_t;

void buf_init(buf_t *b);
void buf_free(buf_t *b);
void buf_clear(buf_t *b);

/* Ensure at least `extra` writable bytes after len. */
void buf_reserve(buf_t *b, size_t extra);

void buf_append(buf_t *b, const void *p, size_t n);
void buf_appendstr(buf_t *b, const char *s);
void buf_appendf(buf_t *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

/* Mark n readable bytes as consumed. */
void buf_consume(buf_t *b, size_t n);

/* Release the allocation if the buffer is empty and larger than `limit`. */
void buf_trim_idle(buf_t *b, size_t limit);

static inline const char *buf_rptr(const buf_t *b) { return b->data + b->pos; }
static inline size_t buf_rlen(const buf_t *b) { return b->len - b->pos; }

#endif
