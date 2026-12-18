/* test_dict.c - hash table behaviour, including incremental rehashing. */
#include <stdint.h>
#include <stdio.h>

#include "dict.h"
#include "mem.h"
#include "test.h"

static int freed;
static void count_free(void *p) {
    freed++;
    xfree(p);
}

static void key_of(int i, char *buf, size_t *len) { *len = (size_t)snprintf(buf, 32, "key:%d", i); }

static void test_basic(void) {
    dict_t *d = dict_create(NULL);
    CHECK(dict_size(d) == 0);
    CHECK(dict_find(d, "a", 1) == NULL);
    CHECK(dict_add(d, "a", 1, (void *)1) == 1);
    CHECK(dict_add(d, "a", 1, (void *)2) == 0); /* duplicate refused */
    CHECK(dict_fetch(d, "a", 1) == (void *)1);
    CHECK(dict_set(d, "a", 1, (void *)3) == 0); /* replaced */
    CHECK(dict_fetch(d, "a", 1) == (void *)3);
    CHECK(dict_set(d, "b", 1, (void *)4) == 1); /* inserted */
    CHECK(dict_size(d) == 2);
    CHECK(dict_delete(d, "a", 1) == 1);
    CHECK(dict_delete(d, "a", 1) == 0);
    CHECK(dict_size(d) == 1);
    /* Binary-safe keys: embedded NUL bytes are part of the key. */
    CHECK(dict_add(d, "x\0y", 3, (void *)5) == 1);
    CHECK(dict_fetch(d, "x\0z", 3) == NULL);
    CHECK(dict_fetch(d, "x\0y", 3) == (void *)5);
    dict_release(d);
}

static void test_many_keys_and_rehash(void) {
    dict_t *d = dict_create(count_free);
    freed = 0;
    const int n = 20000;
    char k[32];
    size_t kl;
    int saw_rehash = 0;
    for (int i = 0; i < n; i++) {
        key_of(i, k, &kl);
        int *v = xmalloc(sizeof(int));
        *v = i;
        CHECK(dict_add(d, k, kl, v));
        if (dict_is_rehashing(d)) saw_rehash = 1;
    }
    CHECK(saw_rehash);
    CHECK(dict_size(d) == (size_t)n);
    int ok = 1;
    for (int i = 0; i < n; i++) {
        key_of(i, k, &kl);
        int *v = dict_fetch(d, k, kl);
        if (!v || *v != i) ok = 0;
    }
    CHECK(ok);
    /* Delete every other key; lookups must still work during rehashing. */
    for (int i = 0; i < n; i += 2) {
        key_of(i, k, &kl);
        CHECK(dict_delete(d, k, kl));
    }
    CHECK(dict_size(d) == (size_t)n / 2);
    CHECK(freed == n / 2);
    ok = 1;
    for (int i = 0; i < n; i++) {
        key_of(i, k, &kl);
        int found = dict_fetch(d, k, kl) != NULL;
        if (found != (i % 2 == 1)) ok = 0;
    }
    CHECK(ok);
    dict_release(d);
    CHECK(freed == n);
}

static void test_iterator(void) {
    dict_t *d = dict_create(NULL);
    char k[32];
    size_t kl;
    for (int i = 0; i < 1000; i++) {
        key_of(i, k, &kl);
        dict_add(d, k, kl, (void *)(intptr_t)(i + 1));
    }
    /* Iterate mid-rehash: every key exactly once. */
    static unsigned char seen[1000];
    memset(seen, 0, sizeof(seen));
    dict_iter_t it;
    dict_iter_init(&it, d);
    dict_entry_t *e;
    size_t count = 0;
    int dup = 0;
    while ((e = dict_next(&it))) {
        intptr_t v = (intptr_t)e->val - 1;
        if (seen[v]) dup = 1;
        seen[v] = 1;
        count++;
    }
    CHECK(d->pauserehash == 1);
    dict_iter_release(&it);
    CHECK(d->pauserehash == 0);
    CHECK(count == 1000);
    CHECK(!dup);
    dict_release(d);
}

static void test_random_and_shrink(void) {
    dict_t *d = dict_create(NULL);
    CHECK(dict_random_entry(d) == NULL);
    char k[32];
    size_t kl;
    for (int i = 0; i < 4096; i++) {
        key_of(i, k, &kl);
        dict_add(d, k, kl, NULL);
    }
    while (dict_rehash(d, 1000)) {
    }
    size_t big = d->ht[0].size;
    for (int i = 0; i < 100; i++) CHECK(dict_random_entry(d) != NULL);
    for (int i = 10; i < 4096; i++) {
        key_of(i, k, &kl);
        dict_delete(d, k, kl);
    }
    dict_try_shrink(d);
    while (dict_rehash(d, 1000)) {
    }
    CHECK(d->ht[0].size < big);
    CHECK(dict_size(d) == 10);
    for (int i = 0; i < 10; i++) {
        key_of(i, k, &kl);
        CHECK(dict_find(d, k, kl) != NULL);
    }
    dict_release(d);
}

static void test_take(void) {
    dict_t *d = dict_create(count_free);
    freed = 0;
    int *v = xmalloc(sizeof(int));
    dict_add(d, "k", 1, v);
    void *out = NULL;
    CHECK(dict_take(d, "k", 1, &out) == 1);
    CHECK(out == v && freed == 0);
    CHECK(dict_take(d, "k", 1, &out) == 0);
    xfree(v);
    dict_release(d);
}

void run_dict_tests(void) {
    RUN(test_basic);
    RUN(test_many_keys_and_rehash);
    RUN(test_iterator);
    RUN(test_random_and_shrink);
    RUN(test_take);
}
