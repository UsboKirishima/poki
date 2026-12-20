/* poki_test_mem.c - Tests for poki_mem. */
#include "poki_test.h"
#include "poki_common.h"
#include "poki_mem.h"

#include <string.h>
#include <stdint.h>

static int test_malloc_free(void) {
    void *p = pokiMalloc(32);
    ASSERT_NOT_NULL(p);
    memset(p, 0xAB, 32);
    pokiFree(p);
    pokiFree(NULL); /* safe */
    return 0;
}

static int test_malloc_zero(void) {
    void *p = pokiMalloc(0);
    ASSERT_NULL(p);
    return 0;
}

static int test_calloc(void) {
    unsigned char *p = (unsigned char *)pokiCalloc(4, 16);
    size_t i = 0;
    ASSERT_NOT_NULL(p);
    for (i = 0; i < 64; i++)
        ASSERT_EQ(p[i], 0);
    pokiFree(p);
    return 0;
}

static int test_calloc_overflow(void) {
    void *p = pokiCalloc(SIZE_MAX, 2);
    ASSERT_NULL(p);
    return 0;
}

static int test_realloc(void) {
    char *p = (char *)pokiMalloc(4);
    char *q = NULL;
    ASSERT_NOT_NULL(p);
    memcpy(p, "abc", 4);
    q = (char *)pokiRealloc(p, 16);
    ASSERT_NOT_NULL(q);
    ASSERT_STR_EQ(q, "abc");
    pokiFree(q);
    return 0;
}

static int test_realloc_null(void) {
    char *p = (char *)pokiRealloc(NULL, 8);
    ASSERT_NOT_NULL(p);
    pokiFree(p);
    return 0;
}

static int test_realloc_zero_frees(void) {
    void *p = pokiMalloc(8);
    void *q = NULL;
    ASSERT_NOT_NULL(p);
    q = pokiRealloc(p, 0);
    ASSERT_NULL(q);
    return 0;
}

static int test_strdup(void) {
    char *p = pokiStrdup("hello");
    ASSERT_NOT_NULL(p);
    ASSERT_STR_EQ(p, "hello");
    pokiFree(p);
    ASSERT_NULL(pokiStrdup(NULL));
    return 0;
}

static int test_mul_size(void) {
    size_t out = 0;
    ASSERT_EQ(pokiMulSize(2, 3, &out), POKI_OK);
    ASSERT_EQ(out, 6);
    ASSERT_EQ(pokiMulSize(SIZE_MAX, 2, &out), POKI_EINVAL);
    ASSERT_EQ(pokiMulSize(1, 1, NULL), POKI_EINVAL);
    return 0;
}

static int test_add_size(void) {
    size_t out = 0;
    ASSERT_EQ(pokiAddSize(2, 3, &out), POKI_OK);
    ASSERT_EQ(out, 5);
    ASSERT_EQ(pokiAddSize(SIZE_MAX, 1, &out), POKI_EINVAL);
    ASSERT_EQ(pokiAddSize(1, 1, NULL), POKI_EINVAL);
    return 0;
}

static int test_zero_secure(void) {
    unsigned char buf[16];
    size_t i = 0;
    memset(buf, 0xAA, sizeof(buf));
    pokiZeroSecure(buf, sizeof(buf));
    for (i = 0; i < sizeof(buf); i++)
        ASSERT_EQ(buf[i], 0);
    pokiZeroSecure(NULL, 10); /* safe */
    pokiZeroSecure(buf, 0);   /* safe */
    return 0;
}

static int test_fail_after(void) {
    void *p = NULL;
    pokiMemFailReset();
    pokiMemFailAfter(1);
    p = pokiMalloc(8); /* first succeeds (countdown 1->0) */
    ASSERT_NOT_NULL(p);
    pokiFree(p);
    p = pokiMalloc(8); /* should fail */
    ASSERT_NULL(p);
    pokiMemFailReset();
    p = pokiMalloc(8);
    ASSERT_NOT_NULL(p);
    pokiFree(p);
    return 0;
}

static int test_live_count(void) {
    void *a = NULL;
    void *b = NULL;
    size_t base = pokiMemLiveCount();
    a = pokiMalloc(8);
    b = pokiMalloc(8);
    ASSERT_EQ((long long)pokiMemLiveCount(), (long long)(base + 2));
    pokiFree(a);
    ASSERT_EQ((long long)pokiMemLiveCount(), (long long)(base + 1));
    pokiFree(b);
    ASSERT_EQ((long long)pokiMemLiveCount(), (long long)base);
    return 0;
}

int main(void) {
    TEST(test_malloc_free);
    TEST(test_malloc_zero);
    TEST(test_calloc);
    TEST(test_calloc_overflow);
    TEST(test_realloc);
    TEST(test_realloc_null);
    TEST(test_realloc_zero_frees);
    TEST(test_strdup);
    TEST(test_mul_size);
    TEST(test_add_size);
    TEST(test_zero_secure);
    TEST(test_fail_after);
    TEST(test_live_count);
    TEST_SUMMARY();
}
