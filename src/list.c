/* list.c - ring-buffer deque. */
#include "list.h"

#include <string.h>

#include "mem.h"

list_t *list_new(void) {
    list_t *l = xmalloc(sizeof(*l));
    l->items = NULL;
    l->head = l->len = l->cap = 0;
    return l;
}

void list_free(list_t *l) {
    if (!l) return;
    for (size_t i = 0; i < l->len; i++) xfree(l->items[(l->head + i) & (l->cap - 1)].ptr);
    xfree(l->items);
    xfree(l);
}

static void grow(list_t *l) {
    size_t ncap = l->cap ? l->cap * 2 : 8;
    litem_t *n = xmalloc(ncap * sizeof(litem_t));
    /* Unwrap the ring into the start of the new array. */
    for (size_t i = 0; i < l->len; i++) n[i] = l->items[(l->head + i) & (l->cap - 1)];
    xfree(l->items);
    l->items = n;
    l->cap = ncap;
    l->head = 0;
}

void list_push_head(list_t *l, const char *p, size_t n) {
    if (l->len == l->cap) grow(l);
    l->head = (l->head - 1) & (l->cap - 1);
    l->items[l->head] = (litem_t){xmemdup(p, n), n};
    l->len++;
}

void list_push_tail(list_t *l, const char *p, size_t n) {
    if (l->len == l->cap) grow(l);
    l->items[(l->head + l->len) & (l->cap - 1)] = (litem_t){xmemdup(p, n), n};
    l->len++;
}

int list_pop_head(list_t *l, litem_t *out) {
    if (l->len == 0) return 0;
    *out = l->items[l->head];
    l->head = (l->head + 1) & (l->cap - 1);
    l->len--;
    return 1;
}

int list_pop_tail(list_t *l, litem_t *out) {
    if (l->len == 0) return 0;
    *out = l->items[(l->head + l->len - 1) & (l->cap - 1)];
    l->len--;
    return 1;
}

const litem_t *list_at(const list_t *l, size_t idx) {
    if (idx >= l->len) return NULL;
    return &l->items[(l->head + idx) & (l->cap - 1)];
}
