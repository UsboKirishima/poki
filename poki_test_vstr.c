/* poki_test_vstr.c - Tests for poki_vstr. */
#include "poki_test.h"
#include "poki_common.h"
#include "poki_mem.h"
#include "poki_vstr.h"

#include <string.h>

static int test_init_free(void) {
    pokiVstr s;
    pokiVstrInit(&s);
    ASSERT_EQ((long long)pokiVstrLen(&s), 0);
    ASSERT_STR_EQ(pokiVstrCStr(&s), "");
    pokiVstrFree(&s);
    pokiVstrFree(&s); /* safe */
    return 0;
}

static int test_append_set(void) {
    pokiVstr s;
    pokiVstrInit(&s);
    ASSERT_EQ(pokiVstrSet(&s, "hello"), POKI_OK);
    ASSERT_STR_EQ(pokiVstrCStr(&s), "hello");
    ASSERT_EQ(pokiVstrAppend(&s, " world"), POKI_OK);
    ASSERT_STR_EQ(pokiVstrCStr(&s), "hello world");
    ASSERT_EQ((long long)pokiVstrLen(&s), 11);
    pokiVstrFree(&s);
    return 0;
}

static int test_append_char_fmt(void) {
    pokiVstr s;
    pokiVstrInit(&s);
    ASSERT_EQ(pokiVstrAppendChar(&s, 'a'), POKI_OK);
    ASSERT_EQ(pokiVstrAppendChar(&s, 'b'), POKI_OK);
    ASSERT_EQ(pokiVstrAppendFmt(&s, "%d", 12), POKI_OK);
    ASSERT_STR_EQ(pokiVstrCStr(&s), "ab12");
    pokiVstrFree(&s);
    return 0;
}

static int test_clear(void) {
    pokiVstr s;
    pokiVstrInit(&s);
    ASSERT_EQ(pokiVstrSet(&s, "data"), POKI_OK);
    pokiVstrClear(&s);
    ASSERT_EQ((long long)pokiVstrLen(&s), 0);
    ASSERT_STR_EQ(pokiVstrCStr(&s), "");
    pokiVstrFree(&s);
    return 0;
}

static int test_oom(void) {
    pokiVstr s;
    int rc = POKI_OK;
    pokiVstrInit(&s);
    pokiMemFailAfter(0); /* fail next allocation */
    rc = pokiVstrAppend(&s, "this should allocate");
    ASSERT_EQ(rc, POKI_ENOMEM);
    pokiMemFailReset();
    pokiVstrFree(&s);
    return 0;
}

static int test_invalid(void) {
    pokiVstr s;
    pokiVstrInit(&s);
    ASSERT_EQ(pokiVstrAppend(NULL, "x"), POKI_EINVAL);
    ASSERT_EQ(pokiVstrAppend(&s, NULL), POKI_EINVAL);
    pokiVstrFree(&s);
    return 0;
}

int main(void) {
    TEST(test_init_free);
    TEST(test_append_set);
    TEST(test_append_char_fmt);
    TEST(test_clear);
    TEST(test_oom);
    TEST(test_invalid);
    TEST_SUMMARY();
}
