/* dict.h - chained hash table with incremental rehashing.
 *
 * Keys are binary-safe byte strings copied into the entry. Values are opaque
 * pointers, optionally freed by a callback. Like Redis, the table grows by
 * creating a second, larger table and moving one bucket at a time on each
 * operation, so no single command pays for a full resize. */
#ifndef KIVI_DICT_H
#define KIVI_DICT_H

#include <stddef.h>
#include <stdint.h>

typedef struct dict_entry {
    struct dict_entry *next;
    void *val;
    size_t klen;
    char key[]; /* klen bytes followed by a NUL */
} dict_entry_t;

typedef struct {
    dict_entry_t **table;
    size_t size; /* always a power of two, or 0 */
    size_t used;
} dict_ht_t;

typedef struct dict {
    dict_ht_t ht[2];
    long rehashidx;  /* -1 when not rehashing */
    int pauserehash; /* >0 while safe iterators are active */
    void (*val_free)(void *);
} dict_t;

typedef struct {
    dict_t *d;
    long index;
    int table;
    int started;
    dict_entry_t *entry, *next_entry;
} dict_iter_t;

/* Set the 128-bit hash seed. Call once at startup, before creating dicts. */
void dict_set_hash_seed(const uint8_t seed[16]);

/* While 0, tables only grow when badly overloaded (used while a fork()ed
 * child is running, to avoid copy-on-write of the whole table). */
void dict_set_resize_enabled(int enabled);

dict_t *dict_create(void (*val_free)(void *));
void dict_release(dict_t *d);
void dict_empty(dict_t *d);

static inline size_t dict_size(const dict_t *d) { return d->ht[0].used + d->ht[1].used; }
static inline int dict_is_rehashing(const dict_t *d) { return d->rehashidx != -1; }

dict_entry_t *dict_find(dict_t *d, const char *key, size_t klen);
void *dict_fetch(dict_t *d, const char *key, size_t klen); /* NULL if missing */

/* Insert; returns 0 (and does nothing) if the key already exists. */
int dict_add(dict_t *d, const char *key, size_t klen, void *val);

/* Insert or replace (freeing the old value). Returns 1 if the key was new. */
int dict_set(dict_t *d, const char *key, size_t klen, void *val);

/* Remove and free. Returns 1 if the key existed. */
int dict_delete(dict_t *d, const char *key, size_t klen);

/* Remove without freeing the value; it is stored in *val. Returns 1 if found. */
int dict_take(dict_t *d, const char *key, size_t klen, void **val);

/* A uniformly-ish random entry, or NULL if empty. Used for expiry sampling. */
dict_entry_t *dict_random_entry(dict_t *d);

/* Do n bucket moves. Returns 1 if rehashing is still in progress. */
int dict_rehash(dict_t *d, int n);

/* Rehash for up to `ms` milliseconds. Returns the number of steps done. */
int dict_rehash_ms(dict_t *d, int ms);

/* Start shrinking the table if it is mostly empty. */
void dict_try_shrink(dict_t *d);

void dict_iter_init(dict_iter_t *it, dict_t *d);
dict_entry_t *dict_next(dict_iter_t *it);
void dict_iter_release(dict_iter_t *it);

/* Exposed for tests. */
uint64_t dict_hash(const char *key, size_t klen);

#endif
