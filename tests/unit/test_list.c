/* test_list.c - ring buffer deque. */
#include "list.h"
#include "mem.h"
#include "test.h"

static void test_push_pop(void) {
    list_t *l = list_new();
    litem_t it;
    CHECK(!list_pop_head(l, &it));
    list_push_tail(l, "b", 1);
    list_push_head(l, "a", 1);
    list_push_tail(l, "c", 1);
    CHECK(list_len(l) == 3);
    CHECK_MEM(list_at(l, 0)->ptr, list_at(l, 0)->len, "a");
    CHECK_MEM(list_at(l, 2)->ptr, list_at(l, 2)->len, "c");
    CHECK(list_at(l, 3) == NULL);
    CHECK(list_pop_tail(l, &it));
    CHECK_MEM(it.ptr, it.len, "c");
    xfree(it.ptr);
    CHECK(list_pop_head(l, &it));
    CHECK_MEM(it.ptr, it.len, "a");
    xfree(it.ptr);
    CHECK(list_len(l) == 1);
    list_free(l);
}

static void test_wraparound_growth(void) {
    /* Push at the head so the ring wraps, then grow it, and check order. */
    list_t *l = list_new();
    char buf[16];
    for (int i = 0; i < 100; i++) {
        int n = snprintf(buf, sizeof(buf), "%d", i);
        if (i % 2)
            list_push_head(l, buf, (size_t)n);
        else
            list_push_tail(l, buf, (size_t)n);
    }
    CHECK(list_len(l) == 100);
    /* Expected: 99 97 ... 3 1 0 2 4 ... 98 */
    int ok = 1;
    for (int i = 0; i < 100; i++) {
        int expect = i < 50 ? 99 - 2 * i : 2 * (i - 50);
        int n = snprintf(buf, sizeof(buf), "%d", expect);
        const litem_t *it = list_at(l, (size_t)i);
        if (it->len != (size_t)n || memcmp(it->ptr, buf, (size_t)n) != 0) ok = 0;
    }
    CHECK(ok);
    list_free(l);
}

void run_list_tests(void) {
    RUN(test_push_pop);
    RUN(test_wraparound_growth);
}
