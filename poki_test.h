/* poki_test.h - Tiny in-house test harness.
 *
 * SPDX-License-Identifier: <LICENSE>
 *
 * Minimal test macros in the spirit of Redis tests. No external framework.
 * A test file defines tests as:
 *
 *   static int test_something(void) {
 *       ASSERT_EQ(1, 1);
 *       return 0;
 *   }
 *
 * and uses TEST(name) in main() with a summary.
 */
#ifndef POKI_TEST_H
#define POKI_TEST_H

#include <stdio.h>
#include <string.h>

static int poki_tests_run = 0;
static int poki_tests_failed = 0;

#define TEST(name)                                                                                 \
    do {                                                                                           \
        int _rc = name();                                                                          \
        poki_tests_run++;                                                                          \
        if (_rc != 0) {                                                                            \
            poki_tests_failed++;                                                                   \
            printf("FAIL: %s\n", #name);                                                           \
        } else {                                                                                   \
            printf("ok:   %s\n", #name);                                                           \
        }                                                                                          \
    } while (0)

#define TEST_SUMMARY()                                                                             \
    do {                                                                                           \
        printf("----\n%d tests, %d failed\n", poki_tests_run, poki_tests_failed);                  \
        return poki_tests_failed == 0 ? 0 : 1;                                                     \
    } while (0)

#define ASSERT_TRUE(cond)                                                                          \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            fprintf(stderr, "  assert failed: %s (%s:%d)\n", #cond, __FILE__, __LINE__);           \
            return 1;                                                                              \
        }                                                                                          \
    } while (0)

#define ASSERT_EQ(a, b)                                                                            \
    do {                                                                                           \
        long long _a = (long long)(a);                                                             \
        long long _b = (long long)(b);                                                             \
        if (_a != _b) {                                                                            \
            fprintf(stderr, "  assert eq failed: %lld != %lld (%s:%d)\n", _a, _b, __FILE__,        \
                    __LINE__);                                                                     \
            return 1;                                                                              \
        }                                                                                          \
    } while (0)

#define ASSERT_NE(a, b)                                                                            \
    do {                                                                                           \
        long long _a = (long long)(a);                                                             \
        long long _b = (long long)(b);                                                             \
        if (_a == _b) {                                                                            \
            fprintf(stderr, "  assert ne failed: %lld == %lld (%s:%d)\n", _a, _b, __FILE__,        \
                    __LINE__);                                                                     \
            return 1;                                                                              \
        }                                                                                          \
    } while (0)

#define ASSERT_STR_EQ(a, b)                                                                        \
    do {                                                                                           \
        const char *_a = (a);                                                                      \
        const char *_b = (b);                                                                      \
        if (_a == NULL || _b == NULL || strcmp(_a, _b) != 0) {                                     \
            fprintf(stderr, "  assert str eq failed: '%s' != '%s' (%s:%d)\n", _a ? _a : "(null)",  \
                    _b ? _b : "(null)", __FILE__, __LINE__);                                       \
            return 1;                                                                              \
        }                                                                                          \
    } while (0)

#define ASSERT_NULL(p)                                                                             \
    do {                                                                                           \
        if ((p) != NULL) {                                                                         \
            fprintf(stderr, "  assert null failed (%s:%d)\n", __FILE__, __LINE__);                 \
            return 1;                                                                              \
        }                                                                                          \
    } while (0)

#define ASSERT_NOT_NULL(p)                                                                         \
    do {                                                                                           \
        if ((p) == NULL) {                                                                         \
            fprintf(stderr, "  assert not null failed (%s:%d)\n", __FILE__, __LINE__);             \
            return 1;                                                                              \
        }                                                                                          \
    } while (0)

#endif /* POKI_TEST_H */
