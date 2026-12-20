/* poki_test_log.c - Tests for poki_log. */
#include "poki_test.h"
#include "poki_common.h"
#include "poki_log.h"

#include <stdio.h>
#include <string.h>

static int test_level_name(void) {
    ASSERT_STR_EQ(pokiLogLevelName(POKI_LOG_ERROR), "error");
    ASSERT_STR_EQ(pokiLogLevelName(POKI_LOG_WARN), "warn");
    ASSERT_STR_EQ(pokiLogLevelName(POKI_LOG_INFO), "info");
    ASSERT_STR_EQ(pokiLogLevelName(POKI_LOG_DEBUG), "debug");
    ASSERT_STR_EQ(pokiLogLevelName(99), "unknown");
    return 0;
}

static int test_set_get_level(void) {
    int old = pokiLogGetLevel();
    pokiLogSetLevel(POKI_LOG_DEBUG);
    ASSERT_EQ(pokiLogGetLevel(), POKI_LOG_DEBUG);
    pokiLogSetLevel(POKI_LOG_ERROR);
    ASSERT_EQ(pokiLogGetLevel(), POKI_LOG_ERROR);
    pokiLogSetLevel(old);
    return 0;
}

static int test_log_writes(void) {
    FILE *fp = tmpfile();
    char buf[256];
    size_t n = 0;
    ASSERT_NOT_NULL(fp);
    pokiLogSetFile(fp);
    pokiLogSetLevel(POKI_LOG_INFO);
    pokiLogInfo("test", "hello %s", "world");
    fflush(fp);
    fseek(fp, 0, SEEK_SET);
    n = fread(buf, 1, sizeof(buf) - 1, fp);
    buf[n] = '\0';
    ASSERT_TRUE(strstr(buf, "[info]") != NULL);
    ASSERT_TRUE(strstr(buf, "test:") != NULL);
    ASSERT_TRUE(strstr(buf, "hello world") != NULL);
    pokiLogSetFile(NULL);
    fclose(fp);
    return 0;
}

static int test_log_filters_level(void) {
    FILE *fp = tmpfile();
    char buf[256];
    size_t n = 0;
    ASSERT_NOT_NULL(fp);
    pokiLogSetFile(fp);
    pokiLogSetLevel(POKI_LOG_WARN);
    pokiLogInfo("test", "hidden");
    fflush(fp);
    fseek(fp, 0, SEEK_SET);
    n = fread(buf, 1, sizeof(buf) - 1, fp);
    buf[n] = '\0';
    ASSERT_EQ((long long)n, 0);
    pokiLogSetFile(NULL);
    pokiLogSetLevel(POKI_LOG_INFO);
    fclose(fp);
    return 0;
}

static const char *redact_hook(int level, const char *msg, char *out, size_t out_size) {
    (void)level;
    (void)msg;
    snprintf(out, out_size, "<redacted>");
    return out;
}

static int test_redaction(void) {
    FILE *fp = tmpfile();
    char buf[256];
    size_t n = 0;
    ASSERT_NOT_NULL(fp);
    pokiLogSetFile(fp);
    pokiLogSetLevel(POKI_LOG_INFO);
    pokiLogSetRedact(redact_hook);
    pokiLogInfo("test", "secret=%s", "token123");
    fflush(fp);
    fseek(fp, 0, SEEK_SET);
    n = fread(buf, 1, sizeof(buf) - 1, fp);
    buf[n] = '\0';
    ASSERT_TRUE(strstr(buf, "<redacted>") != NULL);
    ASSERT_TRUE(strstr(buf, "token123") == NULL);
    pokiLogSetRedact(NULL);
    pokiLogSetFile(NULL);
    pokiLogSetLevel(POKI_LOG_INFO);
    fclose(fp);
    return 0;
}

int main(void) {
    TEST(test_level_name);
    TEST(test_set_get_level);
    TEST(test_log_writes);
    TEST(test_log_filters_level);
    TEST(test_redaction);
    TEST_SUMMARY();
}
