/* test.h - a minimal unit test harness. */
#ifndef KIVI_TEST_H
#define KIVI_TEST_H

#include <stdio.h>
#include <string.h>

extern int test_checks;
extern int test_failures;

#define CHECK(cond)                                                                                \
    do {                                                                                           \
        test_checks++;                                                                             \
        if (!(cond)) {                                                                             \
            test_failures++;                                                                       \
            fprintf(stderr, "    FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                    \
        }                                                                                          \
    } while (0)

#define CHECK_MEM(ptr, len, lit) CHECK((len) == sizeof(lit) - 1 && memcmp((ptr), (lit), (len)) == 0)

#define RUN(fn)                                                                                    \
    do {                                                                                           \
        printf("  %s\n", #fn);                                                                     \
        fn();                                                                                      \
    } while (0)

void run_util_tests(void);
void run_dict_tests(void);
void run_list_tests(void);
void run_resp_tests(void);
void run_db_tests(void);

#endif
