/* test_main.c - unit test runner. */
#include <stdint.h>

#include "dict.h"
#include "mem.h"
#include "test.h"

int test_checks = 0;
int test_failures = 0;

int main(void) {
    uint8_t seed[16] = {0};
    dict_set_hash_seed(seed);

    printf("util\n");
    run_util_tests();
    printf("dict\n");
    run_dict_tests();
    printf("list\n");
    run_list_tests();
    printf("resp\n");
    run_resp_tests();
    printf("db\n");
    run_db_tests();

    if (mem_used() != 0) {
        fprintf(stderr, "memory leak: %zu bytes still allocated\n", mem_used());
        test_failures++;
    }
    printf("\n%d checks, %d failures\n", test_checks, test_failures);
    return test_failures ? 1 : 0;
}
