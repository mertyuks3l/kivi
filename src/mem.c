/* mem.c - allocation wrappers.
 *
 * Every allocation in kivi goes through these functions so that INFO can
 * report an accurate used_memory figure. malloc_usable_size() gives the real
 * size of each block, so the counter matches what the allocator holds. */
#include "mem.h"

#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static size_t used_memory;

static void oom(size_t n) {
    fprintf(stderr, "kivi: out of memory allocating %zu bytes\n", n);
    abort();
}

void *xmalloc(size_t n) {
    void *p = malloc(n ? n : 1);
    if (!p) oom(n);
    used_memory += malloc_usable_size(p);
    return p;
}

void *xcalloc(size_t n, size_t size) {
    void *p = calloc(n ? n : 1, size ? size : 1);
    if (!p) oom(n * size);
    used_memory += malloc_usable_size(p);
    return p;
}

void *xrealloc(void *p, size_t n) {
    if (!p) return xmalloc(n);
    size_t old = malloc_usable_size(p);
    void *np = realloc(p, n ? n : 1);
    if (!np) oom(n);
    used_memory -= old;
    used_memory += malloc_usable_size(np);
    return np;
}

void xfree(void *p) {
    if (!p) return;
    used_memory -= malloc_usable_size(p);
    free(p);
}

char *xmemdup(const void *p, size_t n) {
    char *d = xmalloc(n + 1);
    if (n) memcpy(d, p, n);
    d[n] = '\0';
    return d;
}

size_t mem_used(void) { return used_memory; }
