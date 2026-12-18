/* dict.c - chained hash table with incremental rehashing. */
#include "dict.h"

#include <string.h>

#include "mem.h"
#include "siphash.h"
#include "util.h"

#define DICT_INITIAL_SIZE 4
#define DICT_FORCE_RESIZE_RATIO 5

static uint8_t hash_seed[16];
static int resize_enabled = 1;

void dict_set_hash_seed(const uint8_t seed[16]) { memcpy(hash_seed, seed, sizeof(hash_seed)); }
void dict_set_resize_enabled(int enabled) { resize_enabled = enabled; }

uint64_t dict_hash(const char *key, size_t klen) { return siphash13(key, klen, hash_seed); }

/* xorshift64* - a tiny PRNG for random sampling; not security sensitive. */
static uint64_t rng_state = 0x9e3779b97f4a7c15ULL;
static uint64_t rng_next(void) {
    rng_state ^= rng_state >> 12;
    rng_state ^= rng_state << 25;
    rng_state ^= rng_state >> 27;
    return rng_state * 2685821657736338717ULL;
}

static void ht_reset(dict_ht_t *h) {
    h->table = NULL;
    h->size = 0;
    h->used = 0;
}

dict_t *dict_create(void (*val_free)(void *)) {
    dict_t *d = xmalloc(sizeof(*d));
    ht_reset(&d->ht[0]);
    ht_reset(&d->ht[1]);
    d->rehashidx = -1;
    d->pauserehash = 0;
    d->val_free = val_free;
    return d;
}

static void free_entry(dict_t *d, dict_entry_t *e) {
    if (d->val_free) d->val_free(e->val);
    xfree(e);
}

static void ht_clear(dict_t *d, dict_ht_t *h) {
    for (size_t i = 0; i < h->size && h->used > 0; i++) {
        dict_entry_t *e = h->table[i];
        while (e) {
            dict_entry_t *next = e->next;
            free_entry(d, e);
            h->used--;
            e = next;
        }
    }
    xfree(h->table);
    ht_reset(h);
}

void dict_empty(dict_t *d) {
    ht_clear(d, &d->ht[0]);
    ht_clear(d, &d->ht[1]);
    d->rehashidx = -1;
}

void dict_release(dict_t *d) {
    if (!d) return;
    dict_empty(d);
    xfree(d);
}

static size_t next_power(size_t n) {
    size_t i = DICT_INITIAL_SIZE;
    while (i < n) i *= 2;
    return i;
}

static void dict_expand(dict_t *d, size_t size) {
    if (dict_is_rehashing(d)) return;
    size_t realsize = next_power(size);
    if (realsize == d->ht[0].size) return;
    dict_ht_t n = {xcalloc(realsize, sizeof(dict_entry_t *)), realsize, 0};
    if (d->ht[0].table == NULL) {
        d->ht[0] = n;
        return;
    }
    d->ht[1] = n;
    d->rehashidx = 0;
}

int dict_rehash(dict_t *d, int n) {
    int empty_visits = n * 10;
    if (!dict_is_rehashing(d)) return 0;
    while (n-- && d->ht[0].used != 0) {
        while (d->ht[0].table[d->rehashidx] == NULL) {
            d->rehashidx++;
            if (--empty_visits == 0) return 1;
        }
        dict_entry_t *e = d->ht[0].table[d->rehashidx];
        while (e) {
            dict_entry_t *next = e->next;
            size_t idx = dict_hash(e->key, e->klen) & (d->ht[1].size - 1);
            e->next = d->ht[1].table[idx];
            d->ht[1].table[idx] = e;
            d->ht[0].used--;
            d->ht[1].used++;
            e = next;
        }
        d->ht[0].table[d->rehashidx] = NULL;
        d->rehashidx++;
    }
    if (d->ht[0].used == 0) {
        xfree(d->ht[0].table);
        d->ht[0] = d->ht[1];
        ht_reset(&d->ht[1]);
        d->rehashidx = -1;
        return 0;
    }
    return 1;
}

int dict_rehash_ms(dict_t *d, int ms) {
    if (d->pauserehash > 0) return 0;
    int64_t start = mstime();
    int steps = 0;
    while (dict_rehash(d, 100)) {
        steps += 100;
        if (mstime() - start >= ms) break;
    }
    return steps;
}

static void rehash_step(dict_t *d) {
    if (d->pauserehash == 0) dict_rehash(d, 1);
}

static void expand_if_needed(dict_t *d) {
    if (dict_is_rehashing(d)) return;
    if (d->ht[0].size == 0) {
        dict_expand(d, DICT_INITIAL_SIZE);
        return;
    }
    if (d->ht[0].used >= d->ht[0].size &&
        (resize_enabled || d->ht[0].used / d->ht[0].size > DICT_FORCE_RESIZE_RATIO))
        dict_expand(d, d->ht[0].used * 2);
}

void dict_try_shrink(dict_t *d) {
    if (!resize_enabled || dict_is_rehashing(d)) return;
    size_t size = d->ht[0].size, used = d->ht[0].used;
    if (size > DICT_INITIAL_SIZE && used * 8 < size) dict_expand(d, used);
}

dict_entry_t *dict_find(dict_t *d, const char *key, size_t klen) {
    if (dict_size(d) == 0) return NULL;
    if (dict_is_rehashing(d)) rehash_step(d);
    uint64_t h = dict_hash(key, klen);
    for (int t = 0; t <= 1; t++) {
        if (d->ht[t].size == 0) continue;
        dict_entry_t *e = d->ht[t].table[h & (d->ht[t].size - 1)];
        for (; e; e = e->next)
            if (e->klen == klen && memcmp(e->key, key, klen) == 0) return e;
        if (!dict_is_rehashing(d)) break;
    }
    return NULL;
}

void *dict_fetch(dict_t *d, const char *key, size_t klen) {
    dict_entry_t *e = dict_find(d, key, klen);
    return e ? e->val : NULL;
}

int dict_add(dict_t *d, const char *key, size_t klen, void *val) {
    if (dict_find(d, key, klen)) return 0;
    expand_if_needed(d);
    dict_ht_t *h = dict_is_rehashing(d) ? &d->ht[1] : &d->ht[0];
    size_t idx = dict_hash(key, klen) & (h->size - 1);
    dict_entry_t *e = xmalloc(sizeof(*e) + klen + 1);
    memcpy(e->key, key, klen);
    e->key[klen] = '\0';
    e->klen = klen;
    e->val = val;
    e->next = h->table[idx];
    h->table[idx] = e;
    h->used++;
    return 1;
}

int dict_set(dict_t *d, const char *key, size_t klen, void *val) {
    dict_entry_t *e = dict_find(d, key, klen);
    if (!e) return dict_add(d, key, klen, val);
    void *old = e->val;
    e->val = val;
    if (d->val_free && old != val) d->val_free(old);
    return 0;
}

static int generic_delete(dict_t *d, const char *key, size_t klen, int nofree, void **out) {
    if (dict_size(d) == 0) return 0;
    if (dict_is_rehashing(d)) rehash_step(d);
    uint64_t h = dict_hash(key, klen);
    for (int t = 0; t <= 1; t++) {
        if (d->ht[t].size == 0) continue;
        size_t idx = h & (d->ht[t].size - 1);
        dict_entry_t *prev = NULL, *e = d->ht[t].table[idx];
        for (; e; prev = e, e = e->next) {
            if (e->klen != klen || memcmp(e->key, key, klen) != 0) continue;
            if (prev)
                prev->next = e->next;
            else
                d->ht[t].table[idx] = e->next;
            d->ht[t].used--;
            if (nofree) {
                *out = e->val;
                xfree(e);
            } else {
                free_entry(d, e);
            }
            return 1;
        }
        if (!dict_is_rehashing(d)) break;
    }
    return 0;
}

int dict_delete(dict_t *d, const char *key, size_t klen) {
    return generic_delete(d, key, klen, 0, NULL);
}

int dict_take(dict_t *d, const char *key, size_t klen, void **val) {
    return generic_delete(d, key, klen, 1, val);
}

dict_entry_t *dict_random_entry(dict_t *d) {
    if (dict_size(d) == 0) return NULL;
    if (dict_is_rehashing(d)) rehash_step(d);
    dict_entry_t *he = NULL;
    if (dict_is_rehashing(d)) {
        /* Buckets of ht[0] below rehashidx are empty, so skip them. */
        size_t s0 = d->ht[0].size, s1 = d->ht[1].size;
        size_t lo = (size_t)d->rehashidx;
        do {
            size_t h = lo + rng_next() % (s0 + s1 - lo);
            he = h >= s0 ? d->ht[1].table[h - s0] : d->ht[0].table[h];
        } while (!he);
    } else {
        do {
            he = d->ht[0].table[rng_next() & (d->ht[0].size - 1)];
        } while (!he);
    }
    size_t len = 0;
    for (dict_entry_t *e = he; e; e = e->next) len++;
    size_t pick = rng_next() % len;
    while (pick--) he = he->next;
    return he;
}

void dict_iter_init(dict_iter_t *it, dict_t *d) {
    it->d = d;
    it->index = -1;
    it->table = 0;
    it->started = 0;
    it->entry = it->next_entry = NULL;
}

dict_entry_t *dict_next(dict_iter_t *it) {
    dict_t *d = it->d;
    if (!it->started) {
        it->started = 1;
        d->pauserehash++;
    }
    for (;;) {
        if (it->entry == NULL) {
            it->index++;
            if (it->index >= (long)d->ht[it->table].size) {
                if (dict_is_rehashing(d) && it->table == 0) {
                    it->table = 1;
                    it->index = 0;
                } else {
                    return NULL;
                }
            }
            it->entry = d->ht[it->table].table[it->index];
        } else {
            it->entry = it->next_entry;
        }
        if (it->entry) {
            it->next_entry = it->entry->next;
            return it->entry;
        }
    }
}

void dict_iter_release(dict_iter_t *it) {
    if (it->started) it->d->pauserehash--;
    it->started = 0;
}
