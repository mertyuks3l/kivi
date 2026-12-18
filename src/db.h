/* db.h - the keyspace: keys -> objects, plus a second table of expiry times. */
#ifndef KIVI_DB_H
#define KIVI_DB_H

#include <stddef.h>
#include <stdint.h>

#include "dict.h"
#include "object.h"
#include "util.h"

typedef struct {
    dict_t *keys;    /* key -> obj_t* */
    dict_t *expires; /* key -> absolute expiry in ms (stored in the pointer) */
    uint64_t stat_expired;
    int loading; /* while replaying the AOF, never delete keys for being expired */
} db_t;

void db_init(db_t *db);
void db_free(db_t *db);
void db_flush(db_t *db);

/* Look up a key, deleting it first if it has expired ("lazy expiry"). */
obj_t *db_lookup(db_t *db, slice_t key, int64_t now);

/* True if the key exists and is past its expiry (without deleting it). */
int db_is_expired(db_t *db, slice_t key, int64_t now);

/* Store val under key, replacing any old value. Unless keep_ttl, any TTL on
 * the key is cleared, matching Redis SET semantics. */
void db_set(db_t *db, slice_t key, obj_t *val, int keep_ttl);

/* Add a key that is known not to exist. */
void db_add(db_t *db, slice_t key, obj_t *val);

int db_delete(db_t *db, slice_t key);

void db_set_expire(db_t *db, slice_t key, int64_t when_ms);
int64_t db_get_expire(db_t *db, slice_t key); /* -1 if none */
int db_remove_expire(db_t *db, slice_t key);  /* 1 if a TTL was removed */

static inline size_t db_size(const db_t *db) { return dict_size(db->keys); }
static inline size_t db_expires_size(const db_t *db) { return dict_size(db->expires); }

/* Active expiry: sample keys with a TTL and delete expired ones, repeating
 * while a large fraction of the sample was expired, for at most budget_us.
 * Returns the number of keys deleted. */
size_t db_active_expire(db_t *db, int64_t now, int64_t budget_us);

/* Background housekeeping: incremental rehash and shrinking. */
void db_cron(db_t *db);

#endif
