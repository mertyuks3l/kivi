/* list.h - double-ended queue of byte strings, backed by a ring buffer.
 *
 * O(1) push/pop at both ends and O(1) random access by index, which makes
 * LINDEX and LRANGE cheap compared to a linked list. */
#ifndef KIVI_LIST_H
#define KIVI_LIST_H

#include <stddef.h>

typedef struct {
    char *ptr;
    size_t len;
} litem_t;

typedef struct list {
    litem_t *items;
    size_t head; /* index of the first element */
    size_t len;
    size_t cap; /* power of two, or 0 */
} list_t;

list_t *list_new(void);
void list_free(list_t *l);

void list_push_head(list_t *l, const char *p, size_t n);
void list_push_tail(list_t *l, const char *p, size_t n);

/* Pop an element; ownership of out->ptr moves to the caller (free with xfree).
 * Returns 0 if the list is empty. */
int list_pop_head(list_t *l, litem_t *out);
int list_pop_tail(list_t *l, litem_t *out);

/* Element at a 0-based index, or NULL if out of range. */
const litem_t *list_at(const list_t *l, size_t idx);

static inline size_t list_len(const list_t *l) { return l->len; }

#endif
