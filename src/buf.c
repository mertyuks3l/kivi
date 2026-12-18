/* buf.c - growable byte buffer. */
#include "buf.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "mem.h"

void buf_init(buf_t *b) {
    b->data = NULL;
    b->len = b->cap = b->pos = 0;
}

void buf_free(buf_t *b) {
    xfree(b->data);
    buf_init(b);
}

void buf_clear(buf_t *b) { b->len = b->pos = 0; }

static void buf_compact(buf_t *b) {
    if (b->pos == 0) return;
    size_t n = b->len - b->pos;
    if (n) memmove(b->data, b->data + b->pos, n);
    b->len = n;
    b->pos = 0;
}

void buf_reserve(buf_t *b, size_t extra) {
    if (b->cap - b->len >= extra) return;
    /* Reclaim consumed space first if that is enough, or if it is a big chunk. */
    if (b->pos && (b->cap - (b->len - b->pos) >= extra || b->pos >= b->cap / 2)) {
        buf_compact(b);
        if (b->cap - b->len >= extra) return;
    }
    size_t need = b->len + extra;
    size_t ncap = b->cap ? b->cap : 64;
    while (ncap < need) ncap = ncap < (1u << 20) ? ncap * 2 : ncap + (1u << 20);
    b->data = xrealloc(b->data, ncap);
    b->cap = ncap;
}

void buf_append(buf_t *b, const void *p, size_t n) {
    if (n == 0) return;
    buf_reserve(b, n);
    memcpy(b->data + b->len, p, n);
    b->len += n;
}

void buf_appendstr(buf_t *b, const char *s) { buf_append(b, s, strlen(s)); }

void buf_appendf(buf_t *b, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char tmp[256];
    int n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if ((size_t)n < sizeof(tmp)) {
        buf_append(b, tmp, (size_t)n);
        return;
    }
    buf_reserve(b, (size_t)n + 1);
    va_start(ap, fmt);
    vsnprintf(b->data + b->len, (size_t)n + 1, fmt, ap);
    va_end(ap);
    b->len += (size_t)n;
}

void buf_consume(buf_t *b, size_t n) {
    b->pos += n;
    if (b->pos >= b->len) b->pos = b->len = 0;
}

void buf_trim_idle(buf_t *b, size_t limit) {
    if (b->len == 0 && b->cap > limit) buf_free(b);
}
