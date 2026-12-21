/* poki_test_common.c - Tests for poki_common. */
#include "poki_test.h"
#include "poki_common.h"

#include <string.h>

static int test_version(void) {
    const char *v = pokiVersion();
    ASSERT_NOT_NULL(v);
    ASSERT_TRUE(strlen(v) > 0);
    ASSERT_STR_EQ(v, POKI_VERSION_STRING);
    return 0;
}

static int test_strerror_known(void) {
    ASSERT_STR_EQ(pokiStrError(POKI_OK), "success");
    ASSERT_STR_EQ(pokiStrError(POKI_EINVAL), "invalid argument");
    ASSERT_STR_EQ(pokiStrError(POKI_ENOMEM), "out of memory");
    ASSERT_STR_EQ(pokiStrError(POKI_EIO), "input/output error");
    ASSERT_STR_EQ(pokiStrError(POKI_ETIMEOUT), "timed out");
    ASSERT_STR_EQ(pokiStrError(POKI_EPERM), "permission denied");
    ASSERT_STR_EQ(pokiStrError(POKI_EPARSE), "parse error");
    ASSERT_STR_EQ(pokiStrError(POKI_ENOTFOUND), "not found");
    ASSERT_STR_EQ(pokiStrError(POKI_EFULL), "resource full");
    ASSERT_STR_EQ(pokiStrError(POKI_EBUSY), "resource busy");
    ASSERT_STR_EQ(pokiStrError(POKI_ESTATE), "invalid state");
    return 0;
}

static int test_strerror_unknown(void) {
    ASSERT_STR_EQ(pokiStrError(9999), "unknown error");
    ASSERT_STR_EQ(pokiStrError(-9999), "unknown error");
    return 0;
}

static int test_error_codes_negative(void) {
    ASSERT_TRUE(POKI_OK == 0);
    ASSERT_TRUE(POKI_EINVAL < 0);
    ASSERT_TRUE(POKI_ENOMEM < 0);
    ASSERT_TRUE(POKI_EIO < 0);
    ASSERT_TRUE(POKI_EPARSE < 0);
    return 0;
}

int main(void) {
    TEST(test_version);
    TEST(test_strerror_known);
    TEST(test_strerror_unknown);
    TEST(test_error_codes_negative);
    TEST_SUMMARY();
}
