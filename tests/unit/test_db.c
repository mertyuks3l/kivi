/* test_db.c - keyspace: lazy and active expiry. */
#include <stdio.h>

#include "db.h"
#include "test.h"

static slice_t S(const char *s) { return (slice_t){s, strlen(s)}; }

static void test_set_get_ttl(void) {
    db_t db;
    db_init(&db);
    int64_t now = 1000000;
    db_set(&db, S("a"), obj_new_string("1", 1), 0);
    CHECK(db_lookup(&db, S("a"), now) != NULL);
    db_set_expire(&db, S("a"), now + 100);
    CHECK(db_get_expire(&db, S("a")) == now + 100);
    /* SET without KEEPTTL clears the TTL; with KEEPTTL keeps it. */
    db_set(&db, S("a"), obj_new_string("2", 1), 1);
    CHECK(db_get_expire(&db, S("a")) == now + 100);
    db_set(&db, S("a"), obj_new_string("3", 1), 0);
    CHECK(db_get_expire(&db, S("a")) == -1);
    db_free(&db);
}

static void test_lazy_expiry(void) {
    db_t db;
    db_init(&db);
    int64_t now = 1000000;
    db_set(&db, S("k"), obj_new_string("v", 1), 0);
    db_set_expire(&db, S("k"), now + 10);
    CHECK(db_lookup(&db, S("k"), now + 9) != NULL);
    CHECK(db_lookup(&db, S("k"), now + 10) == NULL); /* expires at the deadline */
    CHECK(db_size(&db) == 0 && db_expires_size(&db) == 0);
    CHECK(db.stat_expired == 1);
    /* While loading the AOF, keys are never expired. */
    db.loading = 1;
    db_set(&db, S("k"), obj_new_string("v", 1), 0);
    db_set_expire(&db, S("k"), now - 1);
    CHECK(db_lookup(&db, S("k"), now) != NULL);
    db.loading = 0;
    CHECK(db_lookup(&db, S("k"), now) == NULL);
    db_free(&db);
}

static void test_active_expiry(void) {
    db_t db;
    db_init(&db);
    int64_t now = 1000000;
    char k[32];
    for (int i = 0; i < 1000; i++) {
        int n = snprintf(k, sizeof(k), "tmp:%d", i);
        db_set(&db, (slice_t){k, (size_t)n}, obj_new_string("x", 1), 0);
        db_set_expire(&db, (slice_t){k, (size_t)n}, now - 1);
    }
    for (int i = 0; i < 10; i++) {
        int n = snprintf(k, sizeof(k), "keep:%d", i);
        db_set(&db, (slice_t){k, (size_t)n}, obj_new_string("x", 1), 0);
        db_set_expire(&db, (slice_t){k, (size_t)n}, now + 100000);
    }
    /* Without any lookups, repeated cycles reclaim the expired keys. */
    size_t total = 0;
    for (int i = 0; i < 100 && db_size(&db) > 10; i++) total += db_active_expire(&db, now, 100000);
    CHECK(total == 1000);
    CHECK(db_size(&db) == 10);
    db_free(&db);
}

void run_db_tests(void) {
    RUN(test_set_get_ttl);
    RUN(test_lazy_expiry);
    RUN(test_active_expiry);
}
