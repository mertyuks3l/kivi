/* db.c - the keyspace. */
#include "db.h"

#include <assert.h>
#include <stdint.h>
#include <string.h>

#include "mem.h"

#define ACTIVE_EXPIRE_SAMPLE 20
#define ACTIVE_EXPIRE_REPEAT_PCT 25

#if UINTPTR_MAX >= UINT64_MAX
/* 64-bit: an expiry time fits in the value pointer itself, so the expires
 * table allocates nothing per key. */
#define EXPIRES_VAL_FREE NULL
static void *ms_to_ptr(int64_t ms) { return (void *)(intptr_t)ms; }
static int64_t ptr_to_ms(void *p) { return (int64_t)(intptr_t)p; }
#else
/* 32-bit targets (such as the WebAssembly build): pointers are too small, so
 * each expiry time is boxed. */
#define EXPIRES_VAL_FREE xfree
static void *ms_to_ptr(int64_t ms) {
    int64_t *p = xmalloc(sizeof(*p));
    *p = ms;
    return p;
}
static int64_t ptr_to_ms(void *p) { return *(int64_t *)p; }
#endif

void db_init(db_t *db) {
    db->keys = dict_create(obj_free);
    db->expires = dict_create(EXPIRES_VAL_FREE);
    db->stat_expired = 0;
    db->loading = 0;
}

void db_free(db_t *db) {
    dict_release(db->keys);
    dict_release(db->expires);
    db->keys = db->expires = NULL;
}

void db_flush(db_t *db) {
    dict_empty(db->keys);
    dict_empty(db->expires);
}

int64_t db_get_expire(db_t *db, slice_t key) {
    if (dict_size(db->expires) == 0) return -1;
    dict_entry_t *e = dict_find(db->expires, key.ptr, key.len);
    return e ? ptr_to_ms(e->val) : -1;
}

int db_is_expired(db_t *db, slice_t key, int64_t now) {
    if (db->loading) return 0;
    int64_t when = db_get_expire(db, key);
    return when >= 0 && when <= now;
}

int db_delete(db_t *db, slice_t key) {
    dict_delete(db->expires, key.ptr, key.len);
    return dict_delete(db->keys, key.ptr, key.len);
}

obj_t *db_lookup(db_t *db, slice_t key, int64_t now) {
    if (db_is_expired(db, key, now)) {
        db_delete(db, key);
        db->stat_expired++;
        return NULL;
    }
    return dict_fetch(db->keys, key.ptr, key.len);
}

void db_set(db_t *db, slice_t key, obj_t *val, int keep_ttl) {
    dict_set(db->keys, key.ptr, key.len, val);
    if (!keep_ttl) dict_delete(db->expires, key.ptr, key.len);
}

void db_add(db_t *db, slice_t key, obj_t *val) {
    int added = dict_add(db->keys, key.ptr, key.len, val);
    assert(added);
    (void)added;
}

void db_set_expire(db_t *db, slice_t key, int64_t when_ms) {
    dict_set(db->expires, key.ptr, key.len, ms_to_ptr(when_ms));
}

int db_remove_expire(db_t *db, slice_t key) { return dict_delete(db->expires, key.ptr, key.len); }

size_t db_active_expire(db_t *db, int64_t now, int64_t budget_us) {
    if (db->loading) return 0;
    size_t total = 0;
    int64_t start = ustime();
    for (;;) {
        size_t n = dict_size(db->expires);
        if (n == 0) break;
        if (n > ACTIVE_EXPIRE_SAMPLE) n = ACTIVE_EXPIRE_SAMPLE;
        size_t expired = 0;
        for (size_t i = 0; i < n; i++) {
            dict_entry_t *e = dict_random_entry(db->expires);
            if (!e) break;
            if (ptr_to_ms(e->val) <= now) {
                /* Copy the key: deleting frees the entry that owns it. */
                char stackbuf[256];
                slice_t key = {e->key, e->klen};
                if (e->klen < sizeof(stackbuf)) {
                    memcpy(stackbuf, e->key, e->klen);
                    key.ptr = stackbuf;
                    db_delete(db, key);
                } else {
                    char *copy = xmemdup(e->key, e->klen);
                    key.ptr = copy;
                    db_delete(db, key);
                    xfree(copy);
                }
                expired++;
            }
        }
        total += expired;
        db->stat_expired += expired;
        /* Stop when few sampled keys were expired, or when out of time. */
        if (expired * 100 < n * ACTIVE_EXPIRE_REPEAT_PCT) break;
        if (ustime() - start > budget_us) break;
    }
    return total;
}

void db_cron(db_t *db) {
    dict_try_shrink(db->keys);
    dict_try_shrink(db->expires);
    dict_rehash_ms(db->keys, 1);
    dict_rehash_ms(db->expires, 1);
}
