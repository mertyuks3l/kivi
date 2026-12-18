/* mem.h - allocation wrappers that abort on OOM and track live heap usage. */
#ifndef KIVI_MEM_H
#define KIVI_MEM_H

#include <stddef.h>

void *xmalloc(size_t n);
void *xcalloc(size_t n, size_t size);
void *xrealloc(void *p, size_t n);
void xfree(void *p);

/* Copy n bytes into a fresh NUL-terminated allocation. */
char *xmemdup(const void *p, size_t n);

/* Bytes currently allocated through these wrappers. */
size_t mem_used(void);

#endif
